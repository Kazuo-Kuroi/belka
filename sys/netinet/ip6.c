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
#include <sys/random.h>
#include <sys/stream.h>
#include <sys/stropts.h>
#include <sys/systm.h>

#include <netinet/ip_var.h>
#include <netinet/ip6_ext.h>
#include <netinet/ip6_pmtu.h>
#include <netinet/in_offload.h>
#include <netinet/ip6_var.h>
#include <netinet/spf_var.h>
#include <netinet/spf_rules.h>

#define ETHERTYPE_IPV6  0x86dd
#define IP6_ETHERMTU    1500
#define IP6_LOMTU       (IP6_BASELEN + 65535)
#define IP6_DST_UNREACH 1
#define IP6_PKT_TOOBIG  2
#define IP6_TIME_EXCEEDED 3
#define IP6_PARAM_PROBLEM 4
#define IP6_ERROR_BURST 10
#define IP6_ECHO_REQ    128
#define IP6_ECHO_REPLY  129
#define IP6_ECHO_HLEN   8
#define IP6_UDP_HLEN    8
#define ND6_ROUTER_SOL  133
#define ND6_ROUTER_ADV  134
#define ND6_RS_HLEN     8
#define ND6_RA_HLEN     16
#define ND6_RS_TRIES    3
#define ND6_RS_INTERVAL (4 * HZ)
#define ND6_MAXROUTERS  8
#define ND6_SOLICIT     135
#define ND6_ADVERTISE   136
#define ND6_REDIRECT    137
#define ND6_HLEN        24
#define ND6_OPT_SOURCE  1
#define ND6_OPT_TARGET  2
#define ND6_OPT_PREFIX  3
#define ND6_OPT_MTU     5
#define ND6_PREFIX_LEN  32
#define ND6_PREFIX_L    0x80
#define ND6_PREFIX_A    0x40
#define ND6_MAXPREFIXES 8
#define SLAAC_MAXADDRS  8
#define SLAAC_TWO_HOURS (7200ULL * HZ)
#define ND6_IS_ROUTER   0x80
#define ND6_SOLICITED   0x40    /* High byte of the advertisement flags. */
#define ND6_OVERRIDE    0x20
#define ND6_MAXENTRIES  32
#define ND6_MAXPROBES   3
#define ND6_REACHABLE_MIN (15 * HZ)
#define ND6_REACHABLE_MAX (45 * HZ)
#define ND6_STALE_LIFE  (120 * HZ)
#define ND6_DELAY_TIME  (5 * HZ)
#define ND6_RETRANS     HZ
#define ETHER_ADDRLEN   6
#define ETHER_DLSAPLEN  (ETHER_ADDRLEN + sizeof(uint16_t))

enum ip6_state {
        IP6_IDLE, IP6_BINDING, IP6_JOIN_ALLNODES, IP6_JOIN_SOLICITED,
        IP6_TENTATIVE, IP6_READY, IP6_FAILED
};

enum nd6_state { ND6_INCOMPLETE, ND6_REACHABLE, ND6_STALE, ND6_DELAY, ND6_PROBE };

struct nd6_router {
        uint8_t         nr_addr[16];
        uint64_t        nr_expires;
        uint64_t        nr_lastuse;
};

struct ip6_link;

struct nd6_entry {
        struct nd6_entry *ne_next;
        uint8_t           ne_addr[16];
        uint8_t           ne_mac[ETHER_ADDRLEN];
        enum nd6_state    ne_state;
        unsigned int      ne_probes;
        uint64_t          ne_deadline;
        mblk_t           *ne_packet;
        struct nd6_router *ne_router;
        struct ip6_link   *ne_origin;
};

struct ip6_route_entry {
        struct ip6_route_entry *re_next;
        struct ip6_route        re_route;
};

struct nd6_prefix {
        uint8_t         np_addr[16];
        unsigned int    np_bits;
        uint64_t        np_expires;
};

enum slaac_state { SLAAC_WAIT, SLAAC_TENTATIVE, SLAAC_READY, SLAAC_DUPLICATE };

struct slaac_addr {
        uint8_t          sa_addr[16];
        enum slaac_state sa_state;
        uint64_t         sa_valid;
        uint64_t         sa_preferred;
        uint64_t         sa_dad_until;
};

enum slaac_group { SLAAC_NO_GROUP, SLAAC_JOINING, SLAAC_JOINED };

/* All upper and lower queues share the same module syncq. */
struct ip6_link {
        struct ip6_link *il_next;
        queue_t         *il_wq;
        int              il_muxid;
        char             il_name[IP6_NAMELEN];
        enum ip6_state   il_state;
        uint8_t          il_addr[16];
        unsigned int     il_prefixlen;
        struct ip6_route_entry *il_routes;
        struct nd6_entry *il_neighbors;
        unsigned int     il_nneighbors;
        int64_t          il_nd_timer;
        struct nd6_router il_routers[ND6_MAXROUTERS];
        int64_t          il_rs_timer;
        unsigned int     il_rs_sent;
        int              il_rs_heard;
        uint8_t          il_hlim;
        unsigned int     il_mtu;
        uint32_t         il_offload;    /* DL_OFFLOAD_* its driver does */
        uint32_t         il_tso_max;
        struct ip6_pmtu  il_pmtu;
        struct ip6_reassembly il_reass;
        int64_t          il_reass_timer;
        uint64_t         il_error_window;
        unsigned int     il_error_tokens;
        struct nd6_prefix il_prefixes[ND6_MAXPREFIXES];
        struct slaac_addr il_auto[SLAAC_MAXADDRS];
        uint8_t          il_iid[8];
        uint8_t          il_auto_group[16];
        enum slaac_group il_group_state;
        int64_t          il_slaac_timer;
        uint8_t          il_solicited[16];
        uint8_t          il_mac[ETHER_ADDRLEN];
        int64_t          il_dad_timer;
        queue_t         *il_iocq;
        mblk_t          *il_ioc;
};

struct ip6_upper {
        struct ip6_upper *iu_next;
        queue_t          *iu_rq;
        int               iu_proto;
};

static struct ip6_link *ip6_links;
static struct ip6_upper *ip6_uppers;
static const uint8_t ip6_unspecified[16];
static const uint8_t ip6_loopaddr[16] = { [15] = 1 };
static const uint8_t ip6_allnodes[16] = { 0xff, 0x02, [15] = 1 };
static const uint8_t ip6_allrouters[16] = { 0xff, 0x02, [15] = 2 };
static uint64_t nd6_router_order;

static struct ip6_link *ip6_by_muxid(int);
static void ip6_attach_done(struct ip6_link *, enum ip6_state, int);
static struct nd6_entry *nd6_find(struct ip6_link *, const uint8_t *);
static int ip6_enable_group(struct ip6_link *, const uint8_t *);

static int
ip6_unicast(const uint8_t *addr)
{
        static const uint8_t mapped[12] = { [10] = 0xff, [11] = 0xff };

        return addr[0] != 0xff &&
            memcmp(addr, ip6_unspecified, 16) != 0 &&
            memcmp(addr, ip6_loopaddr, 16) != 0 &&
            memcmp(addr, mapped, sizeof(mapped)) != 0;
}

static uint16_t
ip6_upper_cksum(const mblk_t *mp, size_t off, size_t len, uint8_t proto)
{
        /* Address pair at offsets 8–39, then length and next header. */
        uint32_t sum = in_sum(mp, 8, 32, (uint32_t)len + proto);

        return in_fold(in_sum(mp, off, len, sum));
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

static mblk_t *
ip6_make_icmp(const uint8_t *src, const uint8_t *dst, unsigned int hops,
    uint8_t type, const uint8_t *icmp, size_t len)
{
        uint16_t sum;
        mblk_t *dp = allocb(IP6_BASELEN + len, BPRI_MED);
        uint8_t *ip;

        if (dp == NULL)
                return NULL;
        ip = dp->b_wptr;
        memset(ip, 0, IP6_BASELEN);
        ip[0] = 0x60;
        ip[4] = len >> 8;
        ip[5] = len & 0xff;
        ip[6] = IP6_NH_ICMP;
        ip[7] = hops;
        memcpy(ip + 8, src, 16);
        memcpy(ip + 24, dst, 16);
        memcpy(ip + IP6_BASELEN, icmp, len);
        ip[IP6_BASELEN] = type;
        ip[IP6_BASELEN + 2] = ip[IP6_BASELEN + 3] = 0;
        dp->b_wptr += IP6_BASELEN + len;
        sum = ip6_upper_cksum(dp, IP6_BASELEN, len, IP6_NH_ICMP);
        ip[IP6_BASELEN + 2] = sum >> 8;
        ip[IP6_BASELEN + 3] = sum & 0xff;
        return dp;
}

static uint32_t
ip6_get32(const uint8_t *p)
{
        return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
            (uint32_t)p[2] << 8 | p[3];
}

static void
ip6_put32(uint8_t *p, uint32_t value)
{
        p[0] = value >> 24;
        p[1] = value >> 16;
        p[2] = value >> 8;
        p[3] = value & 0xff;
}

/* Send a complete datagram to an Ethernet next hop. Consumes dp. */
static int
ip6_xmit(struct ip6_link *il, const uint8_t *mac, mblk_t *dp,
    const uint8_t *hop)
{
        uint16_t sap = ETHERTYPE_IPV6;
        mblk_t *cp;
        dl_unitdata_req_t req = {
                .dl_primitive = DL_UNITDATA_REQ,
                .dl_dest_addr_length = ETHER_DLSAPLEN,
                .dl_dest_addr_offset = sizeof(req)
        };

        if (!canputnext(il->il_wq)) {
                freemsg(dp);
                return ENOBUFS;
        }
        cp = allocb(sizeof(req) + ETHER_DLSAPLEN, BPRI_MED);
        if (cp == NULL) {
                freemsg(dp);
                return ENOMEM;
        }
        DB_TYPE(cp) = M_PROTO;
        memcpy(cp->b_wptr, &req, sizeof(req));
        memcpy(cp->b_wptr + sizeof(req), mac, ETHER_ADDRLEN);
        memcpy(cp->b_wptr + sizeof(req) + ETHER_ADDRLEN, &sap, sizeof(sap));
        cp->b_wptr += sizeof(req) + ETHER_DLSAPLEN;
        cp->b_cont = dp;
        if (hop != NULL)
                ip6_pmtu_record(&il->il_pmtu, hop, dp->b_rptr, MBLKL(dp));
        (void)putnext(il->il_wq, cp);
        return 0;
}

static int
ip6_send_icmp(struct ip6_link *il, const uint8_t *mac, const uint8_t *src,
    const uint8_t *dst, unsigned int hops, const uint8_t *icmp, size_t len)
{
        mblk_t *mp = ip6_make_icmp(src, dst, hops, icmp[0], icmp, len);

        if (mp == NULL)
                return ENOMEM;
        if (!spf_ip6(mp, SPF_OUT, il->il_muxid, il->il_name, IP6_BASELEN, MBLKL(mp),
            IP6_NH_ICMP)) {
                freemsg(mp);
                return EACCES;
        }
        return ip6_xmit(il, mac, mp, NULL);
}

/*
 * Fragment a locally generated base-header datagram. All queued datagrams
 * are contiguous, and the caller has already resolved the next hop.
 */
static void
ip6_output_frame(struct ip6_link *il, const uint8_t *mac, const uint8_t *hop,
    mblk_t *mp)
{
        const uint8_t *ip = mp->b_rptr;
        size_t len = MBLKL(mp), mtu, chunk;
        int csum = (il->il_offload & DL_OFFLOAD_CSUM6) != 0;
        uint32_t id;

        mtu = ip6_pmtu_get(&il->il_pmtu, hop, ip, il->il_mtu);
        /*
         * A TCP segment marked for TSO goes whole if the driver cuts it,
         * else is cut here (each piece made contiguous again); a partial
         * checksum is finished here unless the driver will and the
         * datagram is not to be fragmented.
         */
        if ((mp->b_offload & MSGO_TSO) != 0) {
                if (csum && (il->il_offload & DL_OFFLOAD_TSO6) != 0 &&
                    len <= il->il_tso_max &&
                    (mp->b_offload & MSGO_CKPART) != 0 &&
                    (size_t)mp->b_mss + IP6_BASELEN + 60 <= mtu) {
                        (void)ip6_xmit(il, mac, mp, NULL);
                        return;
                }
                for (mblk_t *seg = in_segment(mp, IP6_BASELEN, 1, csum),
                    *next; seg != NULL; seg = next) {
                        next = seg->b_next;
                        seg->b_next = NULL;
                        if (next != NULL)
                                seg->b_offload |= MSGO_MORE;
                        if (pullupmsg(seg, -1))
                                ip6_output_frame(il, mac, hop, seg);
                        else
                                freemsg(seg);
                }
                return;
        }
        if ((mp->b_offload & MSGO_CKPART) != 0 && (!csum || len > mtu) &&
            in_cksum_finish(mp, IP6_BASELEN, ip[6]) != 0) {
                freemsg(mp);
                return;
        }
        if (len <= mtu) {
                (void)ip6_xmit(il, mac, mp, hop);
                return;
        }

        rnd_get(&id, sizeof(id));
        chunk = (mtu - IP6_BASELEN - IP6_FRAGLEN) & ~(size_t)7;
        len -= IP6_BASELEN;
        for (size_t off = 0; off < len; ) {
                size_t payload = len - off < chunk ? len - off : chunk;
                size_t plen = IP6_FRAGLEN + payload;
                unsigned int offset = off | (off + payload < len);
                mblk_t *frag = allocb(IP6_BASELEN + plen, BPRI_MED);
                uint8_t *fp;

                if (frag == NULL)
                        break;
                fp = frag->b_wptr;
                memcpy(fp, ip, IP6_BASELEN);
                fp[4] = plen >> 8;
                fp[5] = plen & 0xff;
                fp[6] = IP6_NH_FRAG;
                fp[40] = ip[6];
                fp[41] = 0;
                fp[42] = offset >> 8;
                fp[43] = offset & 0xff;
                ip6_put32(fp + 44, id);
                memcpy(fp + IP6_BASELEN + IP6_FRAGLEN,
                    ip + IP6_BASELEN + off, payload);
                frag->b_wptr += IP6_BASELEN + plen;
                if (ip6_xmit(il, mac, frag, hop) != 0)
                        break;
                off += payload;
        }
        freemsg(mp);
}

static void
ip6_solicited_node(uint8_t *group, const uint8_t *addr)
{
        static const uint8_t prefix[13] = { 0xff, 2, [11] = 1, [12] = 0xff };

        memcpy(group, prefix, sizeof(prefix));
        memcpy(group + sizeof(prefix), addr + sizeof(prefix), 3);
}

static int
ip6_linklocal(const uint8_t *addr)
{
        return addr[0] == 0xfe && (addr[1] & 0xc0) == 0x80;
}

static int
ip6_prefix_match(const uint8_t *addr, const uint8_t *prefix, unsigned int bits)
{
        unsigned int bytes = bits / 8, rest = bits % 8;

        return memcmp(addr, prefix, bytes) == 0 && (rest == 0 ||
            ((addr[bytes] ^ prefix[bytes]) >> (8 - rest)) == 0);
}

static int
ip6_onlink_bits(const struct ip6_link *il, const uint8_t *addr)
{
        int bits = -1;
        uint64_t now = lbolt;

        if (ip6_linklocal(addr))
                return 128;
        if (ip6_prefix_match(addr, il->il_addr, il->il_prefixlen))
                bits = il->il_prefixlen;
        for (size_t i = 0; i < ND6_MAXPREFIXES; i++) {
                const struct nd6_prefix *np = &il->il_prefixes[i];

                if (np->np_expires > now && (int)np->np_bits > bits &&
                    ip6_prefix_match(addr, np->np_addr, np->np_bits))
                        bits = np->np_bits;
        }
        return bits;
}

static struct slaac_addr *
slaac_find(struct ip6_link *il, const uint8_t *addr)
{
        uint64_t now = lbolt;

        for (size_t i = 0; i < SLAAC_MAXADDRS; i++)
                if (il->il_auto[i].sa_valid > now &&
                    memcmp(il->il_auto[i].sa_addr, addr, 16) == 0)
                        return &il->il_auto[i];
        return NULL;
}

static int
ip6_assigned(struct ip6_link *il, const uint8_t *addr)
{
        struct slaac_addr *sa;

        if (il->il_state != IP6_READY)
                return 0;
        if (memcmp(addr, il->il_addr, 16) == 0)
                return 1;
        sa = slaac_find(il, addr);
        return sa != NULL && sa->sa_state == SLAAC_READY;
}

/*
 * Connected and configured routes are tried first. Prefer a router with
 * a usable neighbor entry, rotating among unconfirmed routers.
 */
static struct ip6_link *
nd6_default_router(struct ip6_link *in, struct nd6_router **router)
{
        struct ip6_link *out = NULL;
        int reachable = 0;
        uint64_t now = lbolt;

        for (struct ip6_link *il = ip6_links; il != NULL; il = il->il_next) {
                if (il->il_state != IP6_READY)
                        continue;
                for (size_t i = 0; i < ND6_MAXROUTERS; i++) {
                        struct nd6_router *nr = &il->il_routers[i];
                        struct nd6_entry *ne;
                        int usable;

                        if (nr->nr_expires <= now)
                                continue;
                        ne = nd6_find(il, nr->nr_addr);
                        usable = ne != NULL && ne->ne_state != ND6_INCOMPLETE;
                        if (out != NULL && (usable < reachable ||
                            (usable && reachable && (out == in || il != in)) ||
                            (!usable && !reachable &&
                            nr->nr_lastuse >= (*router)->nr_lastuse)))
                                continue;
                        out = il;
                        *router = nr;
                        reachable = usable;
                }
        }
        if (out != NULL)
                (*router)->nr_lastuse = ++nd6_router_order;
        return out;
}

/*
 * A link-local destination is scoped to the ingress link. A link-local
 * source also pins the egress link and cannot go through a router.
 */
static struct ip6_link *
ip6_route_lookup(struct ip6_link *in, const uint8_t *src, const uint8_t *dst,
    const uint8_t **hop, struct nd6_router **router)
{
        struct ip6_link *best = NULL;
        int longest = -1, connected = 0;
        int local_source = ip6_linklocal(src);

        *hop = dst;
        if (router != NULL)
                *router = NULL;
        if (ip6_linklocal(dst))
                return in;
        for (struct ip6_link *il = ip6_links; il != NULL; il = il->il_next) {
                int bits;

                if (il->il_state != IP6_READY || (local_source && il != in))
                        continue;
                bits = ip6_onlink_bits(il, dst);
                if (bits >= 0 && (bits > longest || (bits == longest &&
                    (!connected || il == in)))) {
                        best = il;
                        longest = bits;
                        connected = 1;
                        *hop = dst;
                }
                for (struct ip6_route_entry *re = il->il_routes; re != NULL;
                    re = re->re_next) {
                        const struct ip6_route *rt = &re->re_route;
                        int direct = memcmp(rt->ir_gateway,
                            ip6_unspecified, 16) == 0;

                        if ((int)rt->ir_prefixlen < longest ||
                            ((int)rt->ir_prefixlen == longest &&
                            (connected || il != in)) ||
                            (local_source && !direct) ||
                            !ip6_prefix_match(dst, rt->ir_prefix,
                            rt->ir_prefixlen))
                                continue;
                        best = il;
                        longest = rt->ir_prefixlen;
                        connected = 0;
                        *hop = direct ? dst : rt->ir_gateway;
                }
        }
        if (best == NULL && !local_source && router != NULL) {
                best = nd6_default_router(in, router);
                if (best != NULL)
                        *hop = (*router)->nr_addr;
        }
        return best;
}

static struct nd6_entry *
nd6_find(struct ip6_link *il, const uint8_t *addr)
{
        for (struct nd6_entry *ne = il->il_neighbors; ne != NULL;
            ne = ne->ne_next)
                if (memcmp(ne->ne_addr, addr, 16) == 0)
                        return ne;
        return NULL;
}

static struct nd6_router *
nd6_router_find(struct ip6_link *il, const uint8_t *addr)
{
        for (size_t i = 0; i < ND6_MAXROUTERS; i++)
                if (il->il_routers[i].nr_expires != 0 &&
                    memcmp(il->il_routers[i].nr_addr, addr, 16) == 0)
                        return &il->il_routers[i];
        return NULL;
}

/* Discard held datagrams before expiring or reusing a router slot. */
static void
nd6_router_forget(struct ip6_link *il, struct nd6_router *nr)
{
        struct nd6_entry *ne = nd6_find(il, nr->nr_addr);

        if (ne != NULL && ne->ne_router == nr) {
                freemsg(ne->ne_packet);
                ne->ne_packet = NULL;
                ne->ne_router = NULL;
                ne->ne_origin = NULL;
        }
        nr->nr_expires = 0;
}

static void
nd6_remove(struct ip6_link *il, struct nd6_entry **entry)
{
        struct nd6_entry *ne = *entry;

        *entry = ne->ne_next;
        il->il_nneighbors--;
        freemsg(ne->ne_packet);
        kmem_free(ne, sizeof(*ne));
}

static void
nd6_stop(struct ip6_link *il)
{
        if (il->il_nd_timer != 0) {
                quntimeout(RD(il->il_wq), il->il_nd_timer);
                il->il_nd_timer = 0;
        }
        while (il->il_neighbors != NULL)
                nd6_remove(il, &il->il_neighbors);
}

static void
nd6_probe(struct ip6_link *il, struct nd6_entry *ne)
{
        uint8_t ns[ND6_HLEN + 8] = { ND6_SOLICIT };
        uint8_t group[16], group_mac[ETHER_ADDRLEN];
        const uint8_t *dst = ne->ne_addr, *mac = ne->ne_mac;
        const uint8_t *src = il->il_addr;

        if (ne->ne_packet != NULL) {
                struct slaac_addr *sa = slaac_find(il,
                    ne->ne_packet->b_rptr + 8);

                if (sa != NULL && sa->sa_state == SLAAC_READY &&
                    sa->sa_preferred > lbolt)
                        src = sa->sa_addr;
        }

        if (ne->ne_state == ND6_INCOMPLETE) {
                ip6_solicited_node(group, dst);
                ip6_multicast_mac(group_mac, group);
                dst = group;
                mac = group_mac;
        }
        memcpy(ns + 8, ne->ne_addr, 16);
        ns[24] = ND6_OPT_SOURCE;
        ns[25] = 1;
        memcpy(ns + 26, il->il_mac, ETHER_ADDRLEN);
        ne->ne_probes++;
        ne->ne_deadline = lbolt + ND6_RETRANS;
        (void)ip6_send_icmp(il, mac, src, dst, 255, ns, sizeof(ns));
}

static void
nd6_tick(void *arg)
{
        struct ip6_link *il = arg;
        struct nd6_entry **link = &il->il_neighbors, *ne;
        uint64_t now = lbolt;

        il->il_nd_timer = 0;
        while ((ne = *link) != NULL) {
                if (ne->ne_router != NULL && ne->ne_router->nr_expires <= now) {
                        nd6_remove(il, link);
                        continue;
                }
                if (ne->ne_deadline <= now) {
                        switch (ne->ne_state) {
                        case ND6_REACHABLE:
                                ne->ne_state = ND6_STALE;
                                ne->ne_deadline = now + ND6_STALE_LIFE;
                                break;
                        case ND6_DELAY:
                                ne->ne_state = ND6_PROBE;
                                ne->ne_probes = 0;
                                nd6_probe(il, ne);
                                break;
                        case ND6_INCOMPLETE:
                        case ND6_PROBE:
                                if (ne->ne_probes < ND6_MAXPROBES) {
                                        nd6_probe(il, ne);
                                        break;
                                }
                                /* FALLTHROUGH */
                        case ND6_STALE:
                                nd6_remove(il, link);
                                continue;
                        }
                }
                link = &ne->ne_next;
        }
        if (il->il_neighbors != NULL) {
                il->il_nd_timer = qtimeout(RD(il->il_wq), nd6_tick, il,
                    ND6_RETRANS);
                if (il->il_nd_timer == 0)
                        nd6_stop(il);
        }
}

static struct nd6_entry *
nd6_new(struct ip6_link *il, const uint8_t *addr)
{
        struct nd6_entry *ne;

        if (il->il_nneighbors >= ND6_MAXENTRIES)
                return NULL;
        ne = kmem_zalloc(sizeof(*ne), KM_NOSLEEP);
        if (ne == NULL)
                return NULL;
        if (il->il_nd_timer == 0)
                il->il_nd_timer = qtimeout(RD(il->il_wq), nd6_tick, il,
                    ND6_RETRANS);
        if (il->il_nd_timer == 0) {
                kmem_free(ne, sizeof(*ne));
                return NULL;
        }
        memcpy(ne->ne_addr, addr, sizeof(ne->ne_addr));
        ne->ne_next = il->il_neighbors;
        il->il_neighbors = ne;
        il->il_nneighbors++;
        return ne;
}

static void
nd6_learn(struct ip6_link *il, struct nd6_entry *ne, const uint8_t *mac,
    int confirm)
{
        mblk_t *mp = ne->ne_packet;
        struct nd6_router *router = ne->ne_router;
        struct ip6_link *origin = ne->ne_origin;

        ne->ne_packet = NULL;
        ne->ne_router = NULL;
        ne->ne_origin = NULL;
        if (mac != NULL)
                memcpy(ne->ne_mac, mac, ETHER_ADDRLEN);
        if (confirm) {
                uint32_t random;

                rnd_get(&random, sizeof(random));
                ne->ne_state = ND6_REACHABLE;
                ne->ne_deadline = lbolt + ND6_REACHABLE_MIN +
                    random % (ND6_REACHABLE_MAX - ND6_REACHABLE_MIN + 1);
        } else {
                ne->ne_state = ND6_STALE;
                ne->ne_deadline = lbolt + ND6_STALE_LIFE;
        }
        if (mp != NULL) {
                const uint8_t *ip = mp->b_rptr, *hop;
                struct ip6_link *out = ip6_route_lookup(origin, ip + 8,
                    ip + 24, &hop, NULL);
                int routed = router != NULL ?
                    out == NULL && router->nr_expires > lbolt :
                    out == il && memcmp(hop, ne->ne_addr, 16) == 0;

                if (routed && ip6_assigned(origin, ip + 8))
                        ip6_output_frame(il, ne->ne_mac, ne->ne_addr, mp);
                else
                        freemsg(mp);
        }
}

static void
nd6_advertisement(struct ip6_link *il, const uint8_t *target,
    const uint8_t *mac, uint8_t flags)
{
        struct nd6_entry *ne = nd6_find(il, target);
        int confirm = (flags & ND6_SOLICITED) != 0;

        if (ne == NULL || (ne->ne_state == ND6_INCOMPLETE && mac == NULL))
                return;
        if (ne->ne_state != ND6_INCOMPLETE && mac != NULL &&
            memcmp(mac, ne->ne_mac, ETHER_ADDRLEN) != 0 &&
            (flags & ND6_OVERRIDE) == 0) {
                if (ne->ne_state == ND6_REACHABLE)
                        nd6_learn(il, ne, NULL, 0);
                return;
        }
        if ((flags & ND6_IS_ROUTER) == 0) {
                struct nd6_router *nr = nd6_router_find(il, target);

                if (nr != NULL)
                        nd6_router_forget(il, nr);
        }
        if (ne->ne_state == ND6_INCOMPLETE || confirm ||
            (mac != NULL && memcmp(mac, ne->ne_mac, ETHER_ADDRLEN) != 0))
                nd6_learn(il, ne, mac, confirm);
}

/* Consume mp and retain at most the newest packet for an unresolved hop. */
static void
nd6_output(struct ip6_link *il, const uint8_t *hop, mblk_t *mp,
    struct nd6_router *router, struct ip6_link *origin)
{
        struct nd6_entry *ne;

        if (!spf_ip6(mp, SPF_OUT, il->il_muxid, il->il_name, IP6_BASELEN, MBLKL(mp),
            mp->b_rptr[6])) {
                freemsg(mp);
                return;
        }
        ne = nd6_find(il, hop);
        if (ne == NULL) {
                ne = nd6_new(il, hop);
                if (ne == NULL) {
                        freemsg(mp);
                        return;
                }
                ne->ne_state = ND6_INCOMPLETE;
        }
        if (ne->ne_state == ND6_INCOMPLETE) {
                freemsg(ne->ne_packet);
                ne->ne_packet = mp;
                ne->ne_router = router;
                ne->ne_origin = origin;
                if (ne->ne_probes == 0)
                        nd6_probe(il, ne);
                return;
        }
        if (ne->ne_state == ND6_STALE) {
                ne->ne_state = ND6_DELAY;
                ne->ne_deadline = lbolt + ND6_DELAY_TIME;
        }
        ip6_output_frame(il, ne->ne_mac, ne->ne_addr, mp);
}

/* A queued packet describes a next hop from before the route change. */
static void
nd6_drop_pending(void)
{
        for (struct ip6_link *il = ip6_links; il != NULL; il = il->il_next)
                for (struct nd6_entry *ne = il->il_neighbors; ne != NULL;
                    ne = ne->ne_next) {
                        freemsg(ne->ne_packet);
                        ne->ne_packet = NULL;
                        ne->ne_router = NULL;
                        ne->ne_origin = NULL;
                }
}

static mblk_t *
ip6_make_echo_reply(const uint8_t *ip, const uint8_t *icmp, size_t len,
    uint8_t hlim)
{
        return ip6_make_icmp(ip + 24, ip + 8, hlim, IP6_ECHO_REPLY, icmp, len);
}

static void
ip6_echo_reply(struct ip6_link *in, const uint8_t *ip, const uint8_t *icmp,
    size_t len)
{
        const uint8_t *hop;
        struct nd6_router *router;
        struct ip6_link *out = ip6_route_lookup(in, ip + 24, ip + 8, &hop,
            &router);
        mblk_t *mp;

        if (out == NULL)
                return;
        mp = ip6_make_echo_reply(ip, icmp, len, out->il_hlim);
        if (mp != NULL)
                nd6_output(out, hop, mp, router, in);
}

/* Validate the option list and locate one Ethernet address option. */
static int
nd6_options(const uint8_t *icmp, size_t off, size_t len, unsigned int lltype,
    const uint8_t **lladdr)
{
        *lladdr = NULL;
        while (off < len) {
                size_t n;

                if (len - off < 2)
                        return 0;
                n = (size_t)icmp[off + 1] * 8;
                if (n == 0 || n > len - off)
                        return 0;
                if (icmp[off] == lltype) {
                        if (n != 8 || *lladdr != NULL ||
                            !ip6_mac_unicast(icmp + off + 2))
                                return 0;
                        *lladdr = icmp + off + 2;
                }
                off += n;
        }
        return 1;
}

static void
nd6_heard_lladdr(struct ip6_link *il, const uint8_t *addr, const uint8_t *mac)
{
        struct nd6_entry *ne = nd6_find(il, addr);

        if (ne == NULL)
                ne = nd6_new(il, addr);
        if (ne != NULL && (ne->ne_state == ND6_INCOMPLETE ||
            memcmp(mac, ne->ne_mac, ETHER_ADDRLEN) != 0))
                nd6_learn(il, ne, mac, 0);
}

static void
nd6_router_update(struct ip6_link *il, const uint8_t *addr, unsigned int life)
{
        struct nd6_router *nr = nd6_router_find(il, addr);
        uint64_t now = lbolt;

        if (nr != NULL && (life == 0 || nr->nr_expires <= now))
                nd6_router_forget(il, nr);
        if (life == 0)
                return;
        if (nr == NULL)
                for (size_t i = 0; i < ND6_MAXROUTERS; i++)
                        if (il->il_routers[i].nr_expires <= now) {
                                nr = &il->il_routers[i];
                                nd6_router_forget(il, nr);
                                break;
                        }
        if (nr == NULL)
                return;
        if (nr->nr_expires == 0) {
                memcpy(nr->nr_addr, addr, 16);
                nr->nr_lastuse = 0;
        }
        nr->nr_expires = now + (uint64_t)life * HZ;
}

static void
nd6_rs_stop(struct ip6_link *il)
{
        if (il->il_rs_timer != 0) {
                quntimeout(RD(il->il_wq), il->il_rs_timer);
                il->il_rs_timer = 0;
        }
}

static void
nd6_rs_send(void *arg)
{
        struct ip6_link *il = arg;
        uint8_t rs[ND6_RS_HLEN + 8] = { ND6_ROUTER_SOL };
        uint8_t mac[ETHER_ADDRLEN];

        il->il_rs_timer = 0;
        il->il_rs_sent++;
        rs[8] = ND6_OPT_SOURCE;
        rs[9] = 1;
        memcpy(rs + 10, il->il_mac, ETHER_ADDRLEN);
        ip6_multicast_mac(mac, ip6_allrouters);
        (void)ip6_send_icmp(il, mac, il->il_addr, ip6_allrouters, 255,
            rs, sizeof(rs));
        if (!il->il_rs_heard && il->il_rs_sent < ND6_RS_TRIES)
                il->il_rs_timer = qtimeout(RD(il->il_wq), nd6_rs_send, il,
                    ND6_RS_INTERVAL);
}

static uint64_t
nd6_deadline(uint64_t now, uint32_t lifetime)
{
        return lifetime == UINT32_MAX ? UINT64_MAX :
            now + (uint64_t)lifetime * HZ;
}

static void
nd6_prefix_update(struct ip6_link *il, const uint8_t *prefix,
    unsigned int bits, uint32_t valid, uint64_t now)
{
        struct nd6_prefix *slot = NULL;

        for (size_t i = 0; i < ND6_MAXPREFIXES; i++) {
                struct nd6_prefix *np = &il->il_prefixes[i];

                if (np->np_expires <= now) {
                        if (slot == NULL)
                                slot = np;
                } else if (np->np_bits == bits &&
                    ip6_prefix_match(np->np_addr, prefix, bits)) {
                        np->np_expires = valid != 0 ?
                            nd6_deadline(now, valid) : 0;
                        return;
                }
        }
        if (slot != NULL && valid != 0) {
                memcpy(slot->np_addr, prefix, sizeof(slot->np_addr));
                slot->np_bits = bits;
                slot->np_expires = nd6_deadline(now, valid);
        }
}

static int
nd6_dad_probe(struct ip6_link *il, const uint8_t *addr, const uint8_t *group)
{
        uint8_t ns[ND6_HLEN] = { ND6_SOLICIT };
        uint8_t mac[ETHER_ADDRLEN];

        memcpy(ns + 8, addr, 16);
        ip6_multicast_mac(mac, group);
        return ip6_send_icmp(il, mac, ip6_unspecified, group, 255, ns,
            sizeof(ns));
}

static void
slaac_dad(void *arg)
{
        struct ip6_link *il = arg;
        uint64_t now = lbolt, next = UINT64_MAX;

        il->il_slaac_timer = 0;
        if (il->il_group_state == SLAAC_NO_GROUP) {
                if (memcmp(il->il_auto_group, il->il_solicited, 16) != 0) {
                        /*
                         * Join from the timer, outside the provider's
                         * receive path, which may hold its Ethernet lock.
                         */
                        il->il_group_state = SLAAC_JOINING;
                        if (ip6_enable_group(il, il->il_auto_group) != 0)
                                il->il_group_state = SLAAC_NO_GROUP;
                        return;
                }
                il->il_group_state = SLAAC_JOINED;
        }
        for (size_t i = 0; i < SLAAC_MAXADDRS; i++) {
                struct slaac_addr *sa = &il->il_auto[i];

                if (sa->sa_valid <= now)
                        continue;
                if (sa->sa_state == SLAAC_WAIT &&
                    nd6_dad_probe(il, sa->sa_addr, il->il_auto_group) == 0) {
                        sa->sa_state = SLAAC_TENTATIVE;
                        sa->sa_dad_until = lbolt + HZ;
                }
                if (sa->sa_state == SLAAC_TENTATIVE) {
                        if (sa->sa_dad_until <= now)
                                sa->sa_state = SLAAC_READY;
                        else if (sa->sa_dad_until < next)
                                next = sa->sa_dad_until;
                }
        }
        if (next != UINT64_MAX)
                il->il_slaac_timer = qtimeout(RD(il->il_wq), slaac_dad, il,
                    (long)(next - now));
}

static void
slaac_schedule(struct ip6_link *il)
{
        uint32_t random;

        if (il->il_group_state != SLAAC_JOINING && il->il_slaac_timer == 0) {
                rnd_get(&random, sizeof(random));
                il->il_slaac_timer = qtimeout(RD(il->il_wq), slaac_dad, il,
                    1 + random % HZ);
        }
}

static void
slaac_prefix_update(struct ip6_link *il, const uint8_t *prefix, uint32_t valid,
    uint32_t preferred, uint64_t now)
{
        uint8_t addr[16];
        struct slaac_addr *sa;
        uint64_t until = nd6_deadline(now, valid);

        memcpy(addr, prefix, 8);
        memcpy(addr + 8, il->il_iid, 8);
        if (!ip6_unicast(addr) || memcmp(addr, il->il_addr, 16) == 0)
                return;
        sa = slaac_find(il, addr);
        if (sa != NULL) {
                /* Unauthenticated shortening cannot bypass the two-hour rule. */
                if ((uint64_t)valid * HZ > SLAAC_TWO_HOURS ||
                    until > sa->sa_valid)
                        sa->sa_valid = until;
                else if (sa->sa_valid - now > SLAAC_TWO_HOURS)
                        sa->sa_valid = now + SLAAC_TWO_HOURS;
        } else {
                if (valid == 0)
                        return;
                for (size_t i = 0; i < SLAAC_MAXADDRS; i++)
                        if (il->il_auto[i].sa_valid <= now) {
                                sa = &il->il_auto[i];
                                break;
                        }
                if (sa == NULL)
                        return;
                memcpy(sa->sa_addr, addr, sizeof(sa->sa_addr));
                sa->sa_valid = until;
                sa->sa_state = SLAAC_WAIT;
        }
        sa->sa_preferred = nd6_deadline(now, preferred);
        if (sa->sa_state == SLAAC_WAIT || sa->sa_state == SLAAC_TENTATIVE)
                slaac_schedule(il);
}

static void
nd6_ra_options(struct ip6_link *il, const uint8_t *icmp, size_t len)
{
        uint64_t now = lbolt;

        /* The complete option list has already passed nd6_options. */
        for (size_t off = ND6_RA_HLEN; off < len;
            off += (size_t)icmp[off + 1] * 8) {
                const uint8_t *op = icmp + off, *prefix;
                uint32_t valid, preferred;
                unsigned int bits;

                if (op[0] == ND6_OPT_MTU && op[1] == 1) {
                        unsigned int mtu = ip6_get32(op + 4);

                        if (mtu >= IP6_MIN_MTU && mtu <= IP6_ETHERMTU)
                                il->il_mtu = mtu;
                }
                if (op[0] != ND6_OPT_PREFIX || op[1] != ND6_PREFIX_LEN / 8)
                        continue;
                prefix = op + 16;
                bits = op[2];
                if (bits > 128 || ip6_linklocal(prefix) || prefix[0] == 0xff)
                        continue;
                valid = ip6_get32(op + 4);
                preferred = ip6_get32(op + 8);
                if ((op[3] & ND6_PREFIX_L) != 0)
                        nd6_prefix_update(il, prefix, bits, valid, now);
                if ((op[3] & ND6_PREFIX_A) != 0 && bits == 64 &&
                    preferred <= valid)
                        slaac_prefix_update(il, prefix, valid, preferred, now);
        }
}

static void
nd6_router_advertisement(struct ip6_link *il, const uint8_t *ip,
    const uint8_t *icmp, size_t len)
{
        const uint8_t *src = ip + 8, *dst = ip + 24, *lladdr;
        unsigned int life;

        if (il->il_state != IP6_READY || ip[7] != 255 || len < ND6_RA_HLEN ||
            !ip6_linklocal(src) || ip6_assigned(il, src) ||
            (memcmp(dst, ip6_allnodes, 16) != 0 && !ip6_assigned(il, dst)) ||
            !nd6_options(icmp, ND6_RA_HLEN, len, ND6_OPT_SOURCE, &lladdr))
                return;

        life = (unsigned int)icmp[6] << 8 | icmp[7];
        nd6_router_update(il, src, life);
        nd6_ra_options(il, icmp, len);
        if (icmp[4] != 0)
                il->il_hlim = icmp[4];
        if (lladdr != NULL)
                nd6_heard_lladdr(il, src, lladdr);
        if (life != 0) {
                il->il_rs_heard = 1;
                if (il->il_rs_sent != 0)
                        nd6_rs_stop(il);
        }
}

/* Address resolution and DAD use only the link on which the packet arrived. */
static void
ip6_neighbor(struct ip6_link *il, const uint8_t *ip, const uint8_t *icmp,
    size_t len, const uint8_t *mac)
{
        const uint8_t *src = ip + 8, *dst = ip + 24, *lladdr, *target;
        struct slaac_addr *sa;
        int solicit = icmp[0] == ND6_SOLICIT;
        int dad = memcmp(src, ip6_unspecified, 16) == 0;
        int to_allnodes = memcmp(dst, ip6_allnodes, 16) == 0;
        int primary, to_solicited;
        uint8_t target_group[16];
        uint8_t reply[ND6_HLEN + 8] = { ND6_ADVERTISE };
        uint8_t group_mac[ETHER_ADDRLEN];

        if (ip[7] != 255 || len < ND6_HLEN || !ip6_unicast(icmp + 8) ||
            memcmp(mac, il->il_mac, ETHER_ADDRLEN) == 0)
                return;
        target = icmp + 8;
        primary = memcmp(target, il->il_addr, 16) == 0;
        sa = slaac_find(il, target);
        if (solicit && !primary && sa == NULL)
                return;
        ip6_solicited_node(target_group, target);
        to_solicited = memcmp(dst, target_group, 16) == 0;
        if (!nd6_options(icmp, ND6_HLEN, len,
            solicit ? ND6_OPT_SOURCE : ND6_OPT_TARGET, &lladdr))
                return;
        if (solicit) {
                if (dad) {
                        if (!to_solicited || lladdr != NULL)
                                return;
                } else if (!ip6_unicast(src) ||
                    (dst[0] == 0xff && (!to_solicited || lladdr == NULL))) {
                        return;
                }
        } else if (!ip6_unicast(src) ||
            (dst[0] == 0xff && (!to_allnodes ||
            (icmp[4] & ND6_SOLICITED) != 0))) {
                return;
        }
        if (il->il_state != IP6_READY) {
                if (primary && (!solicit || dad))
                        ip6_attach_done(il, IP6_FAILED, EADDRINUSE);
                return;
        }
        if (sa != NULL && sa->sa_state != SLAAC_READY) {
                if (!solicit || dad)
                        sa->sa_state = SLAAC_DUPLICATE;
                return;
        }
        if (!solicit) {
                nd6_advertisement(il, target, lladdr, icmp[4]);
                return;
        }

        memcpy(reply + 8, target, 16);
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
                if (lladdr != NULL) {
                        nd6_heard_lladdr(il, src, lladdr);
                        mac = lladdr;
                }
        }
        (void)ip6_send_icmp(il, mac, target, src, 255, reply, sizeof(reply));
}

/* Bring the advertised packet into one block, leaving Ethernet padding out. */
static size_t
ip6_check_datagram(mblk_t *mp, size_t mtu)
{
        const uint8_t *ip;
        size_t end;

        if (mp == NULL || DB_TYPE(mp) != M_DATA ||
            !pullupmsg(mp, IP6_BASELEN))
                return 0;
        ip = mp->b_rptr;
        end = IP6_BASELEN + ((size_t)ip[4] << 8 | ip[5]);
        if ((ip[0] >> 4) != 6 || ip[7] == 0 || end > mtu ||
            !pullupmsg(mp, end))
                return 0;
        return end;
}

static int
ip6_check_icmp(const mblk_t *mp, size_t end, const struct ip6_walk *walk)
{
        size_t off = walk->iw_upper, len = end - off;

        return walk->iw_proto == IP6_NH_ICMP && len >= IP6_ECHO_HLEN &&
            ip6_upper_cksum(mp, off, len, IP6_NH_ICMP) == 0;
}

/* A transport gets the parsed upper offset and the receiving link's scope. */
static void
ip6_transport_deliver(mblk_t *mp, size_t end, uint8_t proto,
    const struct ip6_datagram *info)
{
        size_t padding = msgdsize(mp) - end;

        for (struct ip6_upper *iu = ip6_uppers; iu != NULL; iu = iu->iu_next) {
                mblk_t *ctl;

                if (iu->iu_proto != proto || !canputnext(iu->iu_rq))
                        continue;
                ctl = allocb(sizeof(*info), BPRI_MED);
                if (ctl == NULL)
                        continue;
                ctl->b_cont = dupmsg(mp);
                if (ctl->b_cont == NULL) {
                        freeb(ctl);
                        continue;
                }
                if (padding != 0 && !adjmsg(ctl->b_cont, -(ssize_t)padding)) {
                        freemsg(ctl);
                        continue;
                }
                DB_TYPE(ctl) = M_CTL;
                memcpy(ctl->b_wptr, info, sizeof(*info));
                ctl->b_wptr += sizeof(*info);
                (void)putnext(iu->iu_rq, ctl);
        }
}

static int
ip6_transport_header(const uint8_t *th, size_t len, uint8_t proto)
{
        size_t hlen;

        if (proto == IPPROTO_UDP)
                return len >= IP6_UDP_HLEN &&
                    ((size_t)th[4] << 8 | th[5]) == len;
        if (len < IP6_TCP_HLEN)
                return 0;
        hlen = (size_t)(th[12] >> 4) * 4;
        return hlen >= IP6_TCP_HLEN && hlen <= len;
}

static int
ip6_transport_valid(const mblk_t *mp, size_t off, size_t end, uint8_t proto)
{
        const uint8_t *th = mp->b_rptr + off;
        size_t len = end - off;

        return ip6_transport_header(th, len, proto) &&
            (proto != IPPROTO_UDP || th[6] != 0 || th[7] != 0) &&
            ((mp->b_offload & (MSGO_CKVALID | MSGO_CKPART)) != 0 ||
            ip6_upper_cksum(mp, off, len, proto) == 0);
}

/* Prefer an address of the destination's scope, then an on-link match. */
static const uint8_t *
ip6_select_source(const struct ip6_link *il, const uint8_t *dst)
{
        const uint8_t *best = il->il_addr;
        int score;
        uint64_t now = lbolt;

        if (ip6_linklocal(dst))
                return best;
        score = ip6_linklocal(best) ? 0 :
            3 + ip6_prefix_match(best, dst, il->il_prefixlen);
        for (size_t i = 0; i < SLAAC_MAXADDRS; i++) {
                const struct slaac_addr *sa = &il->il_auto[i];
                int s;

                if (sa->sa_state != SLAAC_READY || sa->sa_valid <= now)
                        continue;
                s = (sa->sa_preferred > now ? 3 : 1) +
                    ip6_prefix_match(sa->sa_addr, dst, 64);
                if (s > score) {
                        score = s;
                        best = sa->sa_addr;
                }
        }
        return best;
}

static struct ip6_link *
ip6_address_link(struct ip6_link *scope, const uint8_t *addr)
{
        if (scope != NULL)
                return ip6_assigned(scope, addr) ? scope : NULL;
        for (struct ip6_link *il = ip6_links; il != NULL; il = il->il_next)
                if (ip6_assigned(il, addr))
                        return il;
        return NULL;
}

/* Choose the source and route before computing the transport checksum. */
static void
ip6_transport_output(int proto, mblk_t *ctl, struct ip6_datagram info)
{
        struct ip6_link *scope = NULL, *origin = NULL, *local = NULL;
        struct ip6_link *out = NULL;
        struct nd6_router *router = NULL;
        mblk_t *mp = ctl->b_cont;
        uint8_t *ip, *th;
        size_t check = proto == IPPROTO_UDP ? 6 : 16;
        const uint8_t *src, *dst, *hop = NULL;
        size_t len, end;
        uint16_t sum;
        int loop, any;

        if ((proto != IPPROTO_UDP && proto != IPPROTO_TCP) ||
            info.id_offset != IP6_BASELEN || info.id_error != 0 ||
            mp == NULL || DB_TYPE(mp) != M_DATA || !pullupmsg(mp, IP6_BASELEN))
                goto drop;
        if (info.id_scope != 0) {
                scope = ip6_by_muxid(info.id_scope);
                if (scope == NULL || scope->il_state != IP6_READY)
                        goto drop;
        }
        ip = mp->b_rptr;
        len = (size_t)ip[4] << 8 | ip[5];
        end = IP6_BASELEN + len;
        if ((ip[0] >> 4) != 6 || ip[6] != proto ||
            msgdsize(mp) != end || !pullupmsg(mp, end))
                goto drop;
        ip = mp->b_rptr;
        th = ip + IP6_BASELEN;
        if (!ip6_transport_header(th, len, proto) ||
            (th[0] == 0 && th[1] == 0) || (th[2] == 0 && th[3] == 0))
                goto drop;
        src = ip + 8;
        dst = ip + 24;
        any = memcmp(src, ip6_unspecified, 16) == 0;
        loop = memcmp(dst, ip6_loopaddr, 16) == 0;
        if (loop) {
                if (scope != NULL || (!any && memcmp(src, ip6_loopaddr, 16) != 0))
                        goto drop;
                src = ip6_loopaddr;
                ip[7] = 64;
        } else {
                if (!ip6_unicast(dst) || (ip6_linklocal(dst) && scope == NULL))
                        goto drop;
                if (!any) {
                        origin = ip6_address_link(ip6_linklocal(src) ? scope :
                            NULL, src);
                        if (origin == NULL || (ip6_linklocal(src) && scope == NULL))
                                goto drop;
                }
                local = ip6_address_link(scope, dst);
                if (local != NULL) {
                        if (any)
                                src = ip6_select_source(local, dst);
                        ip[7] = local->il_hlim;
                } else {
                        out = ip6_route_lookup(scope != NULL ? scope : origin,
                            src, dst, &hop, &router);
                        if (out == NULL || (scope != NULL && out != scope))
                                goto drop;
                        if (any) {
                                src = ip6_select_source(out, dst);
                                origin = out;
                        }
                        if (ip6_linklocal(src) && memcmp(hop, dst, 16) != 0)
                                goto drop;
                        ip[7] = out->il_hlim;
                }
        }
        if (src != ip + 8)
                memcpy(ip + 8, src, 16);
        /*
         * Left partial (the folded pseudo-header sum) when it stays here
         * or its link's driver finishes checksums; else summed now.
         */
        sum = in_partial(in_sum(mp, 8, 32, (uint32_t)len + proto));
        th[check] = sum >> 8;
        th[check + 1] = sum & 0xff;
        mp->b_offload |= MSGO_CKPART;
        if (!loop && local == NULL &&
            (out->il_offload & DL_OFFLOAD_CSUM6) == 0)
                (void)in_cksum_finish(mp, IP6_BASELEN, proto);
        ctl->b_cont = NULL;
        freeb(ctl);
        if (loop || local != NULL) {
                /* A partial checksum never left memory. */
                mp->b_offload = MSGO_CKVALID;
                info.id_scope = local != NULL ? local->il_muxid : 0;
                info.id_local = 1;
                if (spf_ip6(mp, SPF_OUT, 0, NULL, IP6_BASELEN, end, proto))
                        ip6_transport_deliver(mp, end, proto, &info);
                freemsg(mp);
        } else {
                nd6_output(out, hop, mp, router, origin);
        }
        return;
drop:
        freemsg(ctl);
}

/* Deliver a local datagram to each stream bound to its protocol. */
static void
ip6_local_deliver(mblk_t *mp, int proto)
{
        for (struct ip6_upper *iu = ip6_uppers; iu != NULL; iu = iu->iu_next) {
                mblk_t *copy;

                if (iu->iu_proto != proto || !canputnext(iu->iu_rq))
                        continue;
                copy = dupmsg(mp);
                if (copy != NULL)
                        (void)putnext(iu->iu_rq, copy);
        }
        freemsg(mp);
}

/* The node-local route. Loopback datagrams never enter the Ethernet path. */
static void
ip6_loopback(queue_t *q, mblk_t *mp)
{
        struct ip6_upper *iu = q->q_ptr;
        const uint8_t *ip, *icmp;
        mblk_t *reply = NULL;
        struct ip6_walk walk;
        size_t end;

        if (iu->iu_proto != IP6_NH_ICMP ||
            (end = ip6_check_datagram(mp, IP6_LOMTU)) == 0 ||
            msgdsize(mp) != end)
                goto drop;
        ip = mp->b_rptr;
        if (ip6_walk_headers(ip, end, &walk) != IP6_WALK_UPPER ||
            walk.iw_error || !ip6_check_icmp(mp, end, &walk))
                goto drop;
        icmp = ip + walk.iw_upper;
        if (icmp[1] != 0 || memcmp(ip + 8, ip6_loopaddr, 16) != 0 ||
            memcmp(ip + 24, ip6_loopaddr, 16) != 0)
                goto drop;
        if (!spf_ip6(mp, SPF_OUT, 0, NULL, walk.iw_upper, end,
            IP6_NH_ICMP))
                goto drop;
        switch (icmp[0]) {
        case IP6_ECHO_REQ:
                reply = ip6_make_echo_reply(ip, icmp, end - walk.iw_upper, 64);
                break;
        case IP6_ECHO_REPLY:
                break;
        default:
                goto drop;
        }
        ip6_local_deliver(mp, walk.iw_proto);
        if (reply != NULL) {
                if (spf_ip6(reply, SPF_OUT, 0, NULL, IP6_BASELEN,
                    MBLKL(reply), IP6_NH_ICMP))
                        ip6_local_deliver(reply, IP6_NH_ICMP);
                else
                        freemsg(reply);
        }
        return;
drop:
        freemsg(mp);
}

/* Only a quotation of a recent transmission can change a path estimate. */
static void
ip6_packet_too_big(struct ip6_link *in, const uint8_t *ip, const uint8_t *icmp,
    size_t len)
{
        const uint8_t *quote;
        const struct ip6_tx_record *best = NULL;
        struct ip6_link *out = NULL;
        unsigned int mtu;
        int scoped;

        if (len < 8 + IP6_QUOTE_MIN || !ip6_unicast(ip + 8) ||
            !ip6_assigned(in, ip + 24))
                return;
        quote = icmp + 8;
        if (memcmp(ip + 24, quote + 8, 16) != 0)
                return;
        mtu = ip6_get32(icmp + 4);
        if (mtu < IP6_MIN_MTU || mtu >= IP6_ETHERMTU)
                return;
        scoped = ip6_linklocal(quote + 8) || ip6_linklocal(quote + 24);
        for (struct ip6_link *il = ip6_links; il != NULL; il = il->il_next) {
                const struct ip6_tx_record *tr;

                if (il->il_state != IP6_READY || (scoped && il != in))
                        continue;
                tr = ip6_pmtu_match(&il->il_pmtu, quote, len - 8);
                if (tr != NULL && (best == NULL ||
                    tr->tr_until > best->tr_until)) {
                        best = tr;
                        out = il;
                }
        }
        if (out != NULL)
                ip6_pmtu_reduce(&out->il_pmtu, best, mtu);
}

static int
ip6_nd_type(uint8_t type)
{
        return type >= ND6_ROUTER_SOL && type <= ND6_REDIRECT;
}

/* The caller has excluded invoking ICMPv6 errors. */
static void
ip6_input_error(struct ip6_link *in, const uint8_t *ip, size_t end,
    uint8_t type, uint8_t code, uint32_t pointer, int multicast)
{
        const uint8_t *src = ip + 24, *dst = ip + 8, *hop;
        struct ip6_link *out;
        struct nd6_router *router;
        uint8_t icmp[8 + IP6_ERROR_QUOTE] = { 0 };
        uint64_t now = lbolt;
        mblk_t *mp;

        if (!ip6_unicast(dst))
                return;
        if (src[0] == 0xff && multicast && in->il_state == IP6_READY)
                src = in->il_addr;
        if (!ip6_assigned(in, src))
                return;
        if (now - in->il_error_window >= HZ) {
                in->il_error_window = now;
                in->il_error_tokens = IP6_ERROR_BURST;
        }
        if (in->il_error_tokens == 0)
                return;
        out = ip6_route_lookup(in, src, dst, &hop, &router);
        if (out == NULL)
                return;
        in->il_error_tokens--;
        if (end > IP6_ERROR_QUOTE)
                end = IP6_ERROR_QUOTE;
        icmp[1] = code;
        ip6_put32(icmp + 4, pointer);
        memcpy(icmp + 8, ip, end);
        mp = ip6_make_icmp(src, dst, out->il_hlim, type, icmp, 8 + end);
        if (mp != NULL)
                nd6_output(out, hop, mp, router, in);
}

/* UDP rejected a validated unicast datagram. */
static void
ip6_port_error(mblk_t *ctl, struct ip6_datagram info)
{
        mblk_t *mp = ctl->b_cont;
        struct ip6_link *in;
        size_t end;
        const uint8_t *ip;

        if (mp == NULL || msgdsize(mp) < IP6_BASELEN + IP6_UDP_HLEN ||
            !pullupmsg(mp, -1))
                goto out;
        ip = mp->b_rptr;
        end = IP6_BASELEN + ((size_t)ip[4] << 8 | ip[5]);
        if ((ip[0] >> 4) != 6 || end > MBLKL(mp) ||
            info.id_offset < IP6_BASELEN || info.id_offset > end ||
            end - info.id_offset < IP6_UDP_HLEN)
                goto out;
        if (info.id_local) {
                info.id_error = ECONNREFUSED;
                ip6_transport_deliver(mp, end, IPPROTO_UDP, &info);
        } else if ((in = ip6_by_muxid(info.id_scope)) != NULL &&
            in->il_state == IP6_READY) {
                ip6_input_error(in, ip, end, IP6_DST_UNREACH, 4, 0, 0);
        }
out:
        freemsg(ctl);
}

/* The transport checks the quoted ports and, for TCP, the sequence. */
static void
ip6_transport_error(struct ip6_link *in, const uint8_t *ip, const uint8_t *icmp,
    size_t len)
{
        const uint8_t *quote = icmp + 8;
        struct ip6_datagram info = { .id_scope = in->il_muxid };
        struct ip6_walk walk;
        size_t end;
        mblk_t *mp;

        if (icmp[0] == IP6_DST_UNREACH) {
                switch (icmp[1]) {
                case 0:
                case 6:
                        info.id_error = ENETUNREACH;
                        break;
                case 1:
                case 5:
                        info.id_error = EACCES;
                        break;
                case 2:
                case 3:
                        info.id_error = EHOSTUNREACH;
                        break;
                case 4:
                        info.id_error = ECONNREFUSED;
                        break;
                default:
                        return;
                }
        } else if (icmp[0] == IP6_TIME_EXCEEDED && icmp[1] <= 1) {
                info.id_error = EHOSTUNREACH;
        } else if (icmp[0] == IP6_PARAM_PROBLEM && icmp[1] <= 2) {
                info.id_error = EPROTO;
        } else {
                return;
        }
        if (len < 8 + IP6_BASELEN + 8 || !ip6_unicast(ip + 8) ||
            (quote[0] >> 4) != 6 || memcmp(ip + 24, quote + 8, 16) != 0 ||
            !ip6_unicast(quote + 24) ||
            ip6_address_link(in, quote + 8) == NULL)
                return;
        end = IP6_BASELEN + ((size_t)quote[4] << 8 | quote[5]);
        if (end > len - 8)
                end = len - 8;
        if (ip6_walk_headers(quote, end, &walk) == IP6_WALK_DROP ||
            walk.iw_error || walk.iw_upper == 0 || end - walk.iw_upper < 8 ||
            (walk.iw_proto != IPPROTO_UDP && walk.iw_proto != IPPROTO_TCP))
                return;
        info.id_offset = walk.iw_upper;
        mp = allocb(end, BPRI_MED);
        if (mp == NULL)
                return;
        memcpy(mp->b_wptr, quote, end);
        mp->b_wptr += end;
        ip6_transport_deliver(mp, end, walk.iw_proto, &info);
        freemsg(mp);
}

static void
ip6_reass_timeout(void *arg, const uint8_t *quote, size_t len)
{
        struct ip6_link *il = arg;

        ip6_input_error(il, quote, len, IP6_TIME_EXCEEDED, 1, 0, 0);
}

static void
ip6_reass_tick(void *arg)
{
        struct ip6_link *il = arg;

        il->il_reass_timer = 0;
        if (ip6_reass_expire(&il->il_reass, ip6_reass_timeout, il)) {
                il->il_reass_timer = qtimeout(RD(il->il_wq), ip6_reass_tick,
                    il, HZ);
                if (il->il_reass_timer == 0)
                        ip6_reass_flush(&il->il_reass);
        }
}

static void
ip6_input(struct ip6_link *il, mblk_t *mp)
{
        const dl_unitdata_ind_t *ind = (const void *)mp->b_rptr;
        const uint8_t *mac, *dest, *ip, *dst, *icmp;
        mblk_t *dp = mp->b_cont, *whole = NULL;
        struct ip6_walk walk;
        enum ip6_walk_result result;
        size_t end, len;
        int local, fragmented;

        if (MBLKL(mp) < sizeof(*ind))
                return;
        mac = ip6_dlsap(mp, ind->dl_src_addr_offset, ind->dl_src_addr_length,
            sizeof(*ind));
        dest = ip6_dlsap(mp, ind->dl_dest_addr_offset, ind->dl_dest_addr_length,
            sizeof(*ind));
        if (mac == NULL || dest == NULL || !ip6_mac_unicast(mac) ||
            (end = ip6_check_datagram(dp, (dp->b_offload & MSGO_TSO) != 0 ?
            IP6_BASELEN + 65535 : IP6_ETHERMTU)) == 0)
                return;
        ip = dp->b_rptr;
        dst = ip + 24;
        local = ip6_assigned(il, dst);
        if (il->il_state == IP6_TENTATIVE && memcmp(dst, il->il_addr, 16) == 0)
                local = 1;
        if (local) {
                if (memcmp(dest, il->il_mac, ETHER_ADDRLEN) != 0)
                        return;
        } else {
                uint8_t group_mac[ETHER_ADDRLEN];

                if (memcmp(dst, il->il_solicited, 16) != 0 &&
                    memcmp(dst, ip6_allnodes, 16) != 0 &&
                    (il->il_group_state != SLAAC_JOINED ||
                    memcmp(dst, il->il_auto_group, 16) != 0))
                        return;
                ip6_multicast_mac(group_mac, dst);
                if (memcmp(dest, group_mac, sizeof(group_mac)) != 0)
                        return;
        }
        result = ip6_walk_headers(ip, end, &walk);
        if (result == IP6_WALK_DROP)
                return;
        fragmented = walk.iw_fragment != 0;
        if (walk.iw_error) {
                if (walk.iw_proto == IP6_NH_ICMP && end > walk.iw_upper &&
                    ip[walk.iw_upper] >= 128 &&
                    !(fragmented && ip6_nd_type(ip[walk.iw_upper])) &&
                    spf_ip6(dp, SPF_IN, il->il_muxid, il->il_name, walk.iw_upper, end,
                    walk.iw_proto))
                        ip6_input_error(il, ip, end, IP6_PARAM_PROBLEM,
                            walk.iw_code, walk.iw_pointer, walk.iw_multicast);
                return;
        }
        if (result == IP6_WALK_FRAGMENT) {
                if (!local || il->il_state != IP6_READY ||
                    !ip6_unicast(ip + 8) || (walk.iw_proto == IP6_NH_ICMP &&
                    walk.iw_upper != 0 && ip6_nd_type(ip[walk.iw_upper])))
                        return;
                if (il->il_reass_timer == 0)
                        il->il_reass_timer = qtimeout(RD(il->il_wq),
                            ip6_reass_tick, il, HZ);
                if (il->il_reass_timer == 0)
                        return;
                (void)ip6_reass_expire(&il->il_reass, ip6_reass_timeout, il);
                whole = ip6_reass_input(&il->il_reass, ip, end, &walk);
                if (whole == NULL)
                        return;
                dp = whole;
                ip = dp->b_rptr;
                end = MBLKL(dp);
                if (ip6_walk_headers(ip, end, &walk) != IP6_WALK_UPPER ||
                    walk.iw_error)
                        goto out;
        }
        if (!spf_ip6(dp, SPF_IN, il->il_muxid, il->il_name, walk.iw_upper, end,
            walk.iw_proto))
                goto out;
        if (walk.iw_proto == IPPROTO_UDP || walk.iw_proto == IPPROTO_TCP) {
                if (local && il->il_state == IP6_READY && ip6_unicast(ip + 8) &&
                    ip6_transport_valid(dp, walk.iw_upper, end, walk.iw_proto)) {
                        struct ip6_datagram info = { .id_scope = il->il_muxid,
                            .id_offset = walk.iw_upper };

                        ip6_transport_deliver(dp, end, walk.iw_proto, &info);
                }
                goto out;
        }
        if (!ip6_check_icmp(dp, end, &walk))
                goto out;
        icmp = ip + walk.iw_upper;
        len = end - walk.iw_upper;
        if ((fragmented && ip6_nd_type(icmp[0])) ||
            (icmp[0] >= 128 && icmp[1] != 0))
                goto out;
        switch (icmp[0]) {
        case IP6_DST_UNREACH:
        case IP6_TIME_EXCEEDED:
        case IP6_PARAM_PROBLEM:
                if (local && il->il_state == IP6_READY)
                        ip6_transport_error(il, ip, icmp, len);
                break;
        case IP6_PKT_TOOBIG:
                if (local && icmp[1] == 0)
                        ip6_packet_too_big(il, ip, icmp, len);
                break;
        case ND6_ROUTER_ADV:
                nd6_router_advertisement(il, ip, icmp, len);
                break;
        case ND6_SOLICIT:
        case ND6_ADVERTISE:
                ip6_neighbor(il, ip, icmp, len, mac);
                break;
        case IP6_ECHO_REQ:
                if (local && il->il_state == IP6_READY && ip6_unicast(ip + 8))
                        ip6_echo_reply(il, ip, icmp, len);
                break;
        default:
                break;
        }
out:
        freemsg(whole);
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

static int
ip6_enable_group(struct ip6_link *il, const uint8_t *addr)
{
        dl_enabmulti_req_t req = {
                .dl_primitive = DL_ENABMULTI_REQ,
                .dl_addr_length = ETHER_ADDRLEN,
                .dl_addr_offset = sizeof(req)
        };
        mblk_t *mp = allocb(sizeof(req) + ETHER_ADDRLEN, BPRI_MED);

        if (mp == NULL)
                return ENOMEM;
        DB_TYPE(mp) = M_PROTO;
        memcpy(mp->b_wptr, &req, sizeof(req));
        ip6_multicast_mac(mp->b_wptr + sizeof(req), addr);
        mp->b_wptr += sizeof(req) + ETHER_ADDRLEN;
        (void)putnext(il->il_wq, mp);
        return 0;
}

static void
ip6_join(struct ip6_link *il, enum ip6_state state, const uint8_t *addr)
{
        il->il_state = state;
        if (ip6_enable_group(il, addr) != 0)
                ip6_attach_done(il, IP6_FAILED, ENOMEM);
}

static void
ip6_dad_done(void *arg)
{
        struct ip6_link *il = arg;
        uint32_t random;

        il->il_dad_timer = 0;
        nd6_drop_pending();
        rnd_get(&random, sizeof(random));
        il->il_rs_timer = qtimeout(RD(il->il_wq), nd6_rs_send, il,
            1 + random % HZ);
        ip6_attach_done(il, IP6_READY, 0);
}

static void
ip6_dad_start(struct ip6_link *il)
{
        int error;

        il->il_dad_timer = qtimeout(RD(il->il_wq), ip6_dad_done, il, HZ);
        if (il->il_dad_timer == 0) {
                ip6_attach_done(il, IP6_FAILED, ENOMEM);
                return;
        }
        il->il_state = IP6_TENTATIVE;
        error = nd6_dad_probe(il, il->il_addr, il->il_solicited);
        if (error != 0)
                ip6_attach_done(il, IP6_FAILED, error);
}

static struct ip6_link *
ip6_by_muxid(int muxid)
{
        for (struct ip6_link *il = ip6_links; il != NULL; il = il->il_next)
                if (il->il_muxid == muxid)
                        return il;
        return NULL;
}

static int
ip6_route_ioctl(int cmd, const struct ip6_route *rt)
{
        struct ip6_link *il = ip6_by_muxid(rt->ir_muxid);
        struct ip6_route_entry **link, *re;

        if (il == NULL || il->il_state != IP6_READY)
                return ENXIO;
        if (rt->ir_prefixlen > 128)
                return EINVAL;
        for (unsigned int bit = rt->ir_prefixlen; bit < 128; bit++)
                if ((rt->ir_prefix[bit / 8] & (0x80 >> (bit % 8))) != 0)
                        return EINVAL;
        if (rt->ir_prefix[0] == 0xff ||
            (rt->ir_prefixlen >= 10 && ip6_linklocal(rt->ir_prefix)) ||
            (rt->ir_prefixlen == 128 &&
            memcmp(rt->ir_prefix, ip6_loopaddr, 16) == 0))
                return EINVAL;
        for (link = &il->il_routes; (re = *link) != NULL; link = &re->re_next)
                if (rt->ir_prefixlen == re->re_route.ir_prefixlen &&
                    memcmp(rt->ir_prefix, re->re_route.ir_prefix, 16) == 0)
                        break;
        if (cmd == IP6_ROUTEDEL) {
                if (re == NULL)
                        return ESRCH;
                *link = re->re_next;
                kmem_free(re, sizeof(*re));
        } else {
                if (re != NULL)
                        return EEXIST;
                if (memcmp(rt->ir_gateway, ip6_unspecified, 16) != 0 &&
                    (!ip6_unicast(rt->ir_gateway) ||
                    ip6_onlink_bits(il, rt->ir_gateway) < 0 ||
                    ip6_assigned(il, rt->ir_gateway)))
                        return EINVAL;
                re = kmem_alloc(sizeof(*re), KM_NOSLEEP);
                if (re == NULL)
                        return ENOMEM;
                re->re_route = *rt;
                re->re_next = il->il_routes;
                il->il_routes = re;
        }
        nd6_drop_pending();
        return 0;
}

static int
ip6_attach(queue_t *q, mblk_t *mp, int32_t muxid, const uint8_t *addr,
    unsigned int bits)
{
        struct ip6_link *il;
        dl_bind_req_t bind = {
                .dl_primitive = DL_BIND_REQ,
                .dl_sap = ETHERTYPE_IPV6,
                .dl_service_mode = DL_CLDLS
        };
        mblk_t *bp;
        uint8_t iid_addr[16] = { 0 };

        if (bits > 128 || (addr != NULL && !ip6_unicast(addr)))
                return EINVAL;
        il = ip6_by_muxid(muxid);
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
        rnd_get(il->il_iid, sizeof(il->il_iid));
        il->il_iid[0] &= 0xfc;          /* Local, individual identifier. */
        il->il_iid[7] |= 1;             /* Keep the identifier nonzero. */
        memcpy(iid_addr + 8, il->il_iid, sizeof(il->il_iid));
        ip6_solicited_node(il->il_auto_group, iid_addr);
        if (addr == NULL) {
                iid_addr[0] = 0xfe;
                iid_addr[1] = 0x80;
                addr = iid_addr;
        }
        memcpy(il->il_addr, addr, sizeof(il->il_addr));
        ip6_solicited_node(il->il_solicited, il->il_addr);
        il->il_prefixlen = bits;
        il->il_hlim = 64;
        il->il_mtu = IP6_ETHERMTU;
        il->il_error_tokens = IP6_ERROR_BURST;
        DB_TYPE(bp) = M_PROTO;
        memcpy(bp->b_wptr, &bind, sizeof(bind));
        bp->b_wptr += sizeof(bind);
        (void)putnext(il->il_wq, bp);
        /* What its driver offloads; none until it says (or if it cannot). */
        il->il_offload = il->il_tso_max = 0;
        if ((bp = allocb(sizeof(dl_offload_req_t), BPRI_MED)) != NULL) {
                dl_offload_req_t off = { DL_OFFLOAD_REQ };

                DB_TYPE(bp) = M_PROTO;
                memcpy(bp->b_wptr, &off, sizeof(off));
                bp->b_wptr += sizeof(off);
                (void)putnext(il->il_wq, bp);
        }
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
                        nd6_stop(il);
                        nd6_rs_stop(il);
                        if (il->il_reass_timer != 0)
                                quntimeout(RD(il->il_wq), il->il_reass_timer);
                        ip6_reass_flush(&il->il_reass);
                        if (il->il_slaac_timer != 0)
                                quntimeout(RD(il->il_wq), il->il_slaac_timer);
                        nd6_drop_pending();
                        while (il->il_routes != NULL) {
                                struct ip6_route_entry *re = il->il_routes;

                                il->il_routes = re->re_next;
                                kmem_free(re, sizeof(*re));
                        }
                        kmem_free(il, sizeof(*il));
                        return 0;
                }
        return EINVAL;
}

static int
ip6_open(queue_t *q, dev_t *devp __unused, int flag __unused,
    int sflag, struct cred *cr __unused)
{
        struct ip6_upper *iu;
        struct stroptions *opts;
        mblk_t *so;

        if (sflag != CLONEOPEN)
                return ENXIO;
        iu = kmem_zalloc(sizeof(*iu), KM_SLEEP);
        iu->iu_rq = q;
        iu->iu_proto = -1;
        iu->iu_next = ip6_uppers;
        ip6_uppers = iu;
        q->q_ptr = WR(q)->q_ptr = iu;
        if ((so = allocb(sizeof(*opts), BPRI_MED)) != NULL) {
                DB_TYPE(so) = M_SETOPTS;
                opts = (struct stroptions *)so->b_wptr;
                memset(opts, 0, sizeof(*opts));
                opts->so_flags = SO_READOPT;
                opts->so_readopt = RMSGD;
                so->b_wptr += sizeof(*opts);
                (void)putnext(q, so);
        }
        return 0;
}

static int
ip6_close(queue_t *q, int flag __unused, struct cred *cr __unused)
{
        struct ip6_upper *iu = q->q_ptr, **link;

        for (link = &ip6_uppers; *link != NULL; link = &(*link)->iu_next)
                if (*link == iu) {
                        *link = iu->iu_next;
                        break;
                }
        kmem_free(iu, sizeof(*iu));
        q->q_ptr = WR(q)->q_ptr = NULL;
        for (struct ip6_link *il = ip6_links; il != NULL; il = il->il_next)
                if (il->il_iocq == WR(q)) {
                        freemsg(il->il_ioc);
                        il->il_ioc = NULL;
                        il->il_iocq = NULL;
                }
        return 0;
}

/* Name an IPv6 link before it starts admitting packets. */
static int
ip6_set_name(const struct ip6_ifname *req)
{
        struct ip6_link *link = NULL;

        if (req->in_name[0] == '\0' || !spf_ifname_valid(req->in_name) ||
            strcmp(req->in_name, "lo0") == 0 || strcmp(req->in_name, "external") == 0)
                return EINVAL;
        for (struct ip6_link *il = ip6_links; il != NULL; il = il->il_next) {
                if (il->il_muxid == req->in_muxid)
                        link = il;
                else if (strcmp(il->il_name, req->in_name) == 0)
                        return EEXIST;
        }
        if (link == NULL)
                return ENXIO;
        if (link->il_state != IP6_IDLE)
                return EBUSY;
        memcpy(link->il_name, req->in_name, sizeof(link->il_name));
        return 0;
}

static int
ip6_uwput(queue_t *q, mblk_t *mp)
{
        const struct iocblk *ioc = (const void *)mp->b_rptr;
        int error = EINVAL;

        if (DB_TYPE(mp) == M_DATA) {
                ip6_loopback(q, mp);
                return 0;
        }
        if (DB_TYPE(mp) == M_CTL) {
                struct ip6_upper *iu = q->q_ptr;
                struct ip6_datagram info;

                if (MBLKL(mp) != sizeof(info)) {
                        freemsg(mp);
                        return 0;
                }
                memcpy(&info, mp->b_rptr, sizeof(info));
                if (iu->iu_proto == IPPROTO_UDP &&
                    info.id_error == IP6_PORT_UNREACH)
                        ip6_port_error(mp, info);
                else
                        ip6_transport_output(iu->iu_proto, mp, info);
                return 0;
        }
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
                case IP6_IFNAME:
                        if (ioc->ioc_cr == NULL || !CRED_ISROOT(ioc->ioc_cr))
                                error = EPERM;
                        else if (len == sizeof(struct ip6_ifname))
                                error = ip6_set_name(data);
                        break;
                case IP6_IFATTACH: {
                        const struct ip6_ifattach *ia = data;

                        if (ioc->ioc_cr == NULL || !CRED_ISROOT(ioc->ioc_cr)) {
                                error = EPERM;
                        } else if (len == offsetof(struct ip6_ifattach,
                            ia_prefixlen) || len >= sizeof(*ia)) {
                                unsigned int bits = len >= sizeof(*ia) ?
                                    ia->ia_prefixlen : 64;

                                error = ip6_attach(q, mp, ia->ia_muxid,
                                    ia->ia_addr, bits);
                                if (error == 0)
                                        return 0; /* Wait for DAD. */
                        }
                        break;
                }
                case IP6_IFAUTO: {
                        int32_t muxid;

                        if (ioc->ioc_cr == NULL || !CRED_ISROOT(ioc->ioc_cr)) {
                                error = EPERM;
                        } else if (len >= sizeof(muxid)) {
                                memcpy(&muxid, data, sizeof(muxid));
                                error = ip6_attach(q, mp, muxid, NULL, 64);
                                if (error == 0)
                                        return 0;
                        }
                        break;
                }
                case IP6_ROUTEADD:
                case IP6_ROUTEDEL:
                        if (ioc->ioc_cr == NULL || !CRED_ISROOT(ioc->ioc_cr))
                                error = EPERM;
                        else if (len >= sizeof(struct ip6_route))
                                error = ip6_route_ioctl(ioc->ioc_cmd, data);
                        break;
                case IP6_BINDPROTO: {
                        struct ip6_upper *iu = q->q_ptr;
                        int32_t proto;

                        if (ioc->ioc_cr == NULL || !CRED_ISROOT(ioc->ioc_cr)) {
                                error = EPERM;
                        } else if (len >= sizeof(proto)) {
                                memcpy(&proto, data, sizeof(proto));
                                if (proto == IP6_NH_ICMP || proto == IPPROTO_UDP ||
                                    proto == IPPROTO_TCP) {
                                        iu->iu_proto = proto;
                                        error = 0;
                                } else {
                                        error = EPROTONOSUPPORT;
                                }
                        }
                        break;
                }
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
        } else if (prim == DL_OFFLOAD_ACK &&
            MBLKL(mp) >= sizeof(dl_offload_ack_t)) {
                dl_offload_ack_t ack;

                memcpy(&ack, mp->b_rptr, sizeof(ack));
                il->il_offload = ack.dl_flags &
                    (DL_OFFLOAD_CSUM6 | DL_OFFLOAD_TSO6);
                if ((il->il_offload & DL_OFFLOAD_CSUM6) == 0)
                        il->il_offload = 0;
                il->il_tso_max = ack.dl_tso_max;
        } else if (prim == DL_OK_ACK && MBLKL(mp) >= sizeof(dl_ok_ack_t)) {
                const dl_ok_ack_t *ack = (const void *)mp->b_rptr;

                if (ack->dl_correct_primitive == DL_ENABMULTI_REQ) {
                        if (il->il_state == IP6_JOIN_ALLNODES)
                                ip6_join(il, IP6_JOIN_SOLICITED,
                                    il->il_solicited);
                        else if (il->il_state == IP6_JOIN_SOLICITED)
                                ip6_dad_start(il);
                        else if (il->il_group_state == SLAAC_JOINING) {
                                il->il_group_state = SLAAC_JOINED;
                                slaac_dad(il);
                        }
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
                else if (il->il_group_state == SLAAC_JOINING &&
                    ack->dl_error_primitive == DL_ENABMULTI_REQ)
                        il->il_group_state = SLAAC_NO_GROUP;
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
