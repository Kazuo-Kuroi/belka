/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-22
 * SPDX-License-Identifier: MIT
 */

/*
 * IPv4 (RFC 791), with ICMP's echo and its errors (RFC 792), as a
 * multiplexing STREAMS driver, /dev/ip (doc/design/decisions.md, "ARP
 * and IPv4" and "IP forwarding"). Lower streams are DLPI streams, two
 * per interface, one for IPv4 and one for ARP (arp.c); upper streams
 * bind a protocol and send and receive whole datagrams. With forwarding
 * on (IP_SETFORWARD), a router's duties too (RFC 1812): datagrams for
 * others on toward them, and fragmenting what is too big for a link.
 * Every stream and timer of IP's is in one syncq (SQLVL_MODULE), which
 * is what guards the tables.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/compiler.h>
#include <sys/cred.h>
#include <sys/dlpi.h>
#include <sys/errno.h>
#include <sys/ipconf.h>
#include <sys/kmem.h>
#include <sys/param.h>
#include <sys/stream.h>
#include <sys/stropts.h>
#include <sys/systm.h>

#include <net/net_profile.h>

#include <netinet/in.h>
#include <netinet/in_offload.h>
#include <netinet/ip.h>
#include <netinet/ip_var.h>
#include <netinet/spf_var.h>

#define ETHERTYPE_IP    0x0800
#define ETHERTYPE_ARP   0x0806
#define IP_ETHERMTU     1500
#define IP_LOMTU        65535
#define ICMP_ERRRATE    100     /* errors a second, after */
#define ICMP_ERRBURST   100     /* errors at once */

struct ip_if *ip_ifs;
static struct ip_lower *ip_lowers;
static struct ip_rt *ip_routes;
static struct ip_upper *ip_uppers;
static struct ip_if ip_lo;
static int ip_ready;
static int ip_forwarding;               /* IP_SETFORWARD */
static uint16_t ip_nextid = 1;

static const uint8_t ip_bcast_hw[IP_HWADDRLEN] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff
};

static int ip_open(queue_t *, dev_t *, int, int, struct cred *);
static int ip_close(queue_t *, int, struct cred *);
static int ip_uwput(queue_t *, mblk_t *);
static void icmp_toupper(const struct icmp *, size_t);
static int ip_lrput(queue_t *, mblk_t *);
static int ip_lwput(queue_t *, mblk_t *);
static void ip_send(mblk_t *);
static void ip_local(mblk_t *, int);

static struct module_info ip_minfo = {
        0x4950, "ip", 0, INFPSZ, 65536, 8192
};
static struct qinit ip_urinit = {
        NULL, NULL, ip_open, ip_close, NULL, &ip_minfo, NULL
};
static struct qinit ip_uwinit = {
        ip_uwput, NULL, NULL, NULL, NULL, &ip_minfo, NULL
};
static struct qinit ip_lrinit = {
        ip_lrput, NULL, NULL, NULL, NULL, &ip_minfo, NULL
};
static struct qinit ip_lwinit = {
        ip_lwput, NULL, NULL, NULL, NULL, &ip_minfo, NULL
};
struct streamtab ipinfo = { &ip_urinit, &ip_uwinit, &ip_lrinit, &ip_lwinit };

/* --- Checksums and tables. --- */

static uint32_t
in_reduce(uint32_t sum)
{
        while ((sum >> 16) != 0)
                sum = (sum & 0xffff) + (sum >> 16);
        return sum;
}

/* Add a contiguous byte range starting on an even checksum position. */
static uint32_t
in_sum_buf(const uint8_t *p, size_t len, uint32_t sum)
{
        if (len >= sizeof(uint64_t)) {
                uint64_t wide = 0;
                uint32_t words;

                /*
                 * A native word represents four checksum words. Carry
                 * out of bit 63 wraps into bit 0 in ones' complement.
                 * Fold before converting the native byte order.
                 */
                do {
                        uint64_t word;

                        __memcpy_fixed(&word, p, sizeof(word));
                        wide += word;
                        wide += wide < word;
                        p += sizeof(word);
                        len -= sizeof(word);
                } while (len >= sizeof(uint64_t));
                words = (uint16_t)wide + (uint16_t)(wide >> 16) +
                    (uint16_t)(wide >> 32) + (uint16_t)(wide >> 48);
                sum += ntohs((uint16_t)in_reduce(words));
        }
        for (; len > 1; p += 2, len -= 2)
                sum += (uint32_t)p[0] << 8 | p[1];
        if (len > 0)
                sum += (uint32_t)p[0] << 8;
        return sum;
}

/* The Internet checksum of a buffer, in host order. */
uint16_t
in_cksum_buf(const uint8_t *p, size_t len)
{
        return in_fold(in_sum_buf(p, len, 0));
}

/*
 * The ones' complement sum, unfolded, of len bytes of a message from
 * byte off (an even offset), added to sum.
 */
uint32_t
in_sum(const mblk_t *mp, size_t off, size_t len, uint32_t sum)
{
        int odd = 0;

        for (; mp != NULL && len > 0; mp = mp->b_cont) {
                const uint8_t *p = mp->b_rptr;
                size_t n = MBLKL(mp);

                if (off >= n) {
                        off -= n;
                        continue;
                }
                p += off;
                n -= off;
                off = 0;
                if (n > len)
                        n = len;
                len -= n;
                if (odd) {
                        sum += *p++;
                        n--;
                }
                sum = in_reduce(in_sum_buf(p, n, sum));
                odd = (n & 1) != 0;
        }
        return sum;
}

/* The sum of the pseudo-header UDP and TCP checksums cover. */
uint32_t
in_pseudo(in_addr_t src, in_addr_t dst, uint8_t proto, size_t len)
{
        uint32_t s = ntohl(src), d = ntohl(dst);

        return (s >> 16) + (s & 0xffff) + (d >> 16) + (d & 0xffff) +
            proto + (uint32_t)len;
}

/* A sum folded and complemented: the checksum, in host order. */
uint16_t
in_fold(uint32_t sum)
{
        return (uint16_t)~in_reduce(sum);
}

/* The Internet checksum of len bytes of a message, in host order. */
uint16_t
in_cksum(const mblk_t *mp, size_t len)
{
        return in_fold(in_sum(mp, 0, len, 0));
}

static int
ip_masklen(in_addr_t mask)
{
        uint32_t m = ntohl(mask);
        int n = 0;

        while ((m & 0x80000000u) != 0) {
                n++;
                m <<= 1;
        }
        return n;
}

/* A mask is ones, then zeros. */
static int
ip_maskok(in_addr_t mask)
{
        uint32_t inv = ~ntohl(mask);

        return (inv & (inv + 1)) == 0;
}

/* Whether a name field holds its terminating nul. */
static int
strnlen_ok(const char *s, size_t size)
{
        for (size_t i = 0; i < size; i++)
                if (s[i] == '\0')
                        return 1;
        return 0;
}

static struct ip_if *
ip_if_byname(const char *name)
{
        for (struct ip_if *ifp = ip_ifs; ifp != NULL; ifp = ifp->if_next)
                if (strcmp(ifp->if_name, name) == 0)
                        return ifp;
        return NULL;
}

/* The route to dst with the longest prefix, on an interface that is up. */
static struct ip_rt *
ip_route(in_addr_t dst)
{
        struct ip_rt *best = NULL;
        int bestlen = -1;

        for (struct ip_rt *rt = ip_routes; rt != NULL; rt = rt->rt_next) {
                int len = ip_masklen(rt->rt_mask);

                if ((dst & rt->rt_mask) != rt->rt_dst ||
                    (rt->rt_if->if_flags & IPIF_UP) == 0 || len <= bestlen)
                        continue;
                best = rt;
                bestlen = len;
        }
        return best;
}

static int
ip_route_add(in_addr_t dst, in_addr_t mask, in_addr_t gw, struct ip_if *ifp)
{
        struct ip_rt *rt;

        for (rt = ip_routes; rt != NULL; rt = rt->rt_next)
                if (rt->rt_dst == (dst & mask) && rt->rt_mask == mask)
                        return EEXIST;
        if ((rt = kmem_zalloc(sizeof(*rt), KM_NOSLEEP)) == NULL)
                return ENOMEM;
        rt->rt_dst = dst & mask;
        rt->rt_mask = mask;
        rt->rt_gateway = gw;
        rt->rt_if = ifp;
        rt->rt_next = ip_routes;
        ip_routes = rt;
        return 0;
}

/* Remove the routes through ifp (only its subnet's, if direct). */
static void
ip_route_purge(struct ip_if *ifp, int direct)
{
        struct ip_rt **link = &ip_routes, *rt;

        while ((rt = *link) != NULL) {
                if (rt->rt_if == ifp && (!direct || rt->rt_gateway == 0)) {
                        *link = rt->rt_next;
                        kmem_free(rt, sizeof(*rt));
                } else {
                        link = &rt->rt_next;
                }
        }
}

/* 1 if dst is one of ours, 2 if a broadcast we take, else 0. */
static int
ip_ours(in_addr_t dst)
{
        if (dst == INADDR_BROADCAST)
                return 2;
        if ((ntohl(dst) >> 24) == 127)
                return 1;
        for (struct ip_if *ifp = ip_ifs; ifp != NULL; ifp = ifp->if_next) {
                if ((ifp->if_flags & IPIF_UP) == 0 || ifp->if_addr == 0)
                        continue;
                if (dst == ifp->if_addr)
                        return 1;
                if ((ifp->if_flags & IPIF_BROADCAST) != 0 &&
                    dst == (ifp->if_addr | ~ifp->if_mask))
                        return 2;
        }
        return 0;
}

/* Multicast or reserved: 224.0.0.0 and above, the broadcast among them. */
static int
ip_classde(in_addr_t a)
{
        return (ntohl(a) >> 28) >= 0xe;
}

/*
 * An address no one host on the network has, which a router passes on
 * neither to nor from (RFC 1812 5.3.7): 0.0.0.0/8, 127.0.0.0/8, the
 * broadcast, multicast and reserved.
 */
static int
ip_martian(in_addr_t a)
{
        uint32_t h = ntohl(a);

        return (h >> 24) == 0 || (h >> 24) == 127 || ip_classde(a);
}

static void
ip_init(void)
{
        memcpy(ip_lo.if_name, "lo0", 4);
        ip_lo.if_addr = htonl(0x7f000001);
        ip_lo.if_mask = htonl(0xff000000);
        ip_lo.if_flags = IPIF_UP | IPIF_LOOPBACK | IPIF_RUNNING;
        ip_lo.if_mtu = IP_LOMTU;
        ip_ifs = &ip_lo;
        (void)ip_route_add(ip_lo.if_addr, ip_lo.if_mask, 0, &ip_lo);
        ip_ready = 1;
}

/* --- Output. --- */

/* Send a datagram on ifp to the station hw, by its IPv4 lower stream. */
void
ip_xmit(struct ip_if *ifp, const uint8_t *hw, mblk_t *mp)
{
        dl_unitdata_req_t req;
        uint16_t sap = ETHERTYPE_IP;
        mblk_t *cp;
        queue_t *wq = ifp->if_ip != NULL ? ifp->if_ip->il_wq : NULL;

        if (wq == NULL || !canputnext(wq) ||
            (cp = allocb(sizeof(req) + IP_HWADDRLEN + 2, BPRI_MED)) == NULL) {
                ifp->if_drops++;
                freemsg(mp);
                return;
        }
        memset(&req, 0, sizeof(req));
        req.dl_primitive = DL_UNITDATA_REQ;
        req.dl_dest_addr_length = IP_HWADDRLEN + 2;
        req.dl_dest_addr_offset = sizeof(req);
        cp->b_datap->db_type = M_PROTO;
        memcpy(cp->b_wptr, &req, sizeof(req));
        memcpy(cp->b_wptr + sizeof(req), hw, IP_HWADDRLEN);
        memcpy(cp->b_wptr + sizeof(req) + IP_HWADDRLEN, &sap, 2);
        cp->b_wptr += sizeof(req) + IP_HWADDRLEN + 2;
        cp->b_cont = mp;
        ifp->if_opackets++;
        (void)putnext(wq, cp);
}

/* A datagram to its next hop on ifp: hop by ARP, or (bcast) to all. */
static void
ip_hop(struct ip_if *ifp, int bcast, in_addr_t hop, mblk_t *mp)
{
        if (bcast)
                ip_xmit(ifp, ip_bcast_hw, mp);
        else
                arp_resolve(ifp, hop, mp);
}

/* len bytes of a message from byte off, into to. */
static void
ip_copydata(const mblk_t *mp, size_t off, size_t len, uint8_t *to)
{
        for (; mp != NULL && len > 0; mp = mp->b_cont) {
                size_t n = MBLKL(mp);

                if (off >= n) {
                        off -= n;
                        continue;
                }
                n -= off;
                if (n > len)
                        n = len;
                memcpy(to, mp->b_rptr + off, n);
                to += n;
                len -= n;
                off = 0;
        }
}

/*
 * The header of the fragments after the first, from the datagram's (hdr,
 * hlen bytes) into out: the options whose copied flag is set, padded to
 * a word (RFC 791). Its length.
 */
static size_t
ip_fraghdr(const uint8_t *hdr, size_t hlen, uint8_t *out)
{
        size_t i = IP_MINHLEN, olen = IP_MINHLEN;

        memcpy(out, hdr, IP_MINHLEN);
        while (i < hlen) {
                uint8_t type = hdr[i];
                size_t n;

                if (type == 0)
                        break;          /* the end of the options */
                if (type == 1) {
                        i++;            /* a no-op, not copied */
                        continue;
                }
                if (i + 1 >= hlen || (n = hdr[i + 1]) < 2 || i + n > hlen)
                        break;
                if ((type & 0x80) != 0) {
                        memcpy(out + olen, hdr + i, n);
                        olen += n;
                }
                i += n;
        }
        while (olen % 4 != 0)
                out[olen++] = 0;
        out[0] = (uint8_t)(0x40 | (olen / 4));
        return olen;
}

/*
 * A datagram too big for ifp in fragments (RFC 791), each on to the
 * next hop; not one at all if it may not be fragmented. Frees mp.
 */
static void
ip_fragment(struct ip_if *ifp, int bcast, in_addr_t hop, mblk_t *mp)
{
        struct ip *ip = (struct ip *)mp->b_rptr;
        size_t hlen = IP_HLEN(ip), plen = msgdsize(mp) - hlen, ohlen, chunk;
        uint16_t off = ntohs(ip->ip_off);
        uint8_t hdr[60], ohdr[60];

        if ((off & IP_DF) != 0 || ifp->if_mtu < 60 + 8) {
                /*
                 * Ours, and not to be fragmented: its transport hears, as
                 * a router's "fragmentation needed" would say, what the
                 * link takes (path MTU discovery, RFC 1191).
                 */
                if ((off & IP_DF) != 0 && ip_ours(ip->ip_src) == 1 &&
                    pullupmsg(mp, (ssize_t)(hlen + 8))) {
                        uint8_t m[ICMP_MINLEN + 60 + 8];

                        memset(m, 0, ICMP_MINLEN);
                        m[0] = ICMP_UNREACH;
                        m[1] = ICMP_UNREACH_NEEDFRAG;
                        m[6] = (uint8_t)(ifp->if_mtu >> 8);
                        m[7] = (uint8_t)ifp->if_mtu;
                        memcpy(m + ICMP_MINLEN, mp->b_rptr, hlen + 8);
                        icmp_toupper((const struct icmp *)m,
                            ICMP_MINLEN + hlen + 8);
                }
                ifp->if_drops++;
                freemsg(mp);
                return;
        }
        memcpy(hdr, ip, hlen);
        ohlen = ip_fraghdr(hdr, hlen, ohdr);
        for (size_t pos = 0; pos < plen; pos += chunk) {
                size_t h = pos == 0 ? hlen : ohlen;
                int more;
                struct ip *fip;
                mblk_t *fp;

                chunk = (ifp->if_mtu - h) & ~(size_t)7;
                if (chunk > plen - pos)
                        chunk = plen - pos;
                more = pos + chunk < plen || (off & IP_MF) != 0;
                if ((fp = allocb(h + chunk, BPRI_MED)) == NULL) {
                        ifp->if_drops++;
                        break;          /* the rest is lost with it */
                }
                memcpy(fp->b_wptr, pos == 0 ? hdr : ohdr, h);
                ip_copydata(mp, hlen + pos, chunk, fp->b_wptr + h);
                fp->b_wptr += h + chunk;
                fip = (struct ip *)fp->b_rptr;
                fip->ip_len = htons((uint16_t)(h + chunk));
                fip->ip_off = htons((uint16_t)(((off & IP_OFFMASK) +
                    pos / 8) | (more ? IP_MF : 0)));
                fip->ip_sum = 0;
                fip->ip_sum = htons(in_cksum(fp, h));
                ip_hop(ifp, bcast, hop, fp);
        }
        freemsg(mp);
}

/*
 * Out by ifp. A TCP segment marked for TSO goes whole if the driver
 * cuts it, else is cut here; a partial checksum is left for the driver
 * if it finishes them and the datagram is not to be fragmented, else
 * finished here. Then fragments if it must.
 */
static void
ip_send_out(struct ip_if *ifp, int bcast, in_addr_t hop, mblk_t *mp)
{
        size_t len = msgdsize(mp);
        int csum = (ifp->if_offload & DL_OFFLOAD_CSUM4) != 0;

        if ((mp->b_offload & MSGO_TSO) != 0) {
                struct ip *ip = (struct ip *)mp->b_rptr;

                if (csum && (ifp->if_offload & DL_OFFLOAD_TSO4) != 0 &&
                    len <= ifp->if_tso_max && !bcast &&
                    (mp->b_offload & MSGO_CKPART) != 0) {
                        ip_hop(ifp, bcast, hop, mp);
                        return;
                }
                for (mblk_t *seg = in_segment(mp, IP_HLEN(ip), 0, csum),
                    *next; seg != NULL; seg = next) {
                        next = seg->b_next;
                        seg->b_next = NULL;
                        if (next != NULL)
                                seg->b_offload |= MSGO_MORE;
                        ip_send_out(ifp, bcast, hop, seg);
                }
                return;
        }
        if ((mp->b_offload & MSGO_CKPART) != 0 &&
            (!csum || len > ifp->if_mtu)) {
                struct ip *ip = (struct ip *)mp->b_rptr;

                if (in_cksum_finish(mp, IP_HLEN(ip), ip->ip_p) != 0) {
                        ifp->if_drops++;
                        freemsg(mp);
                        return;
                }
        }
        if (len > ifp->if_mtu)
                ip_fragment(ifp, bcast, hop, mp);
        else
                ip_hop(ifp, bcast, hop, mp);
}

/*
 * Whether a datagram of ours to dst may leave its TCP or UDP checksum
 * partial: it stays here, or leaves by an interface whose driver
 * finishes checksums.
 */
static int
ip_partial_ok(in_addr_t dst)
{
        struct ip_rt *rt;

        if (ip_ours(dst) == 1)
                return 1;
        if (dst == INADDR_BROADCAST || (rt = ip_route(dst)) == NULL)
                return 0;
        return (rt->rt_if->if_flags & IPIF_LOOPBACK) != 0 ||
            (rt->rt_if->if_offload & DL_OFFLOAD_CSUM4) != 0;
}

/*
 * A finished datagram (header contiguous, checksummed): out, in
 * fragments if it must be, or to us.
 */
void
ip_output(mblk_t *mp)
{
        struct ip *ip = (struct ip *)mp->b_rptr;
        in_addr_t dst = ip->ip_dst, hop = dst;
        struct ip_if *ifp;
        struct ip_rt *rt;
        int ours = ip_ours(dst);

        if (ours == 1) {
                if (!spf_ip4(mp, SPF_OUT, 0, NULL)) {
                        freemsg(mp);
                        return;
                }
                ip_lo.if_opackets++;
                ip_lo.if_ipackets++;
                ip_local(mp, 0);
                return;
        }
        if (dst == INADDR_BROADCAST) {
                /* The first interface that can broadcast; and to us. */
                for (ifp = ip_ifs; ifp != NULL; ifp = ifp->if_next)
                        if ((ifp->if_flags & (IPIF_UP | IPIF_BROADCAST)) ==
                            (IPIF_UP | IPIF_BROADCAST))
                                break;
                if (ifp == NULL) {
                        freemsg(mp);
                        return;
                }
        } else {
                if ((rt = ip_route(dst)) == NULL) {
                        freemsg(mp);    /* no route to the host */
                        return;
                }
                ifp = rt->rt_if;
                if ((ifp->if_flags & IPIF_LOOPBACK) != 0) {
                        if (spf_ip4(mp, SPF_OUT, 0, NULL))
                                ip_local(mp, 0);
                        else
                                freemsg(mp);
                        return;
                }
                if (rt->rt_gateway != 0)
                        hop = rt->rt_gateway;
        }
        if (!spf_ip4(mp, SPF_OUT, ours == 2 ? -1 : ifp->if_ip->il_muxid,
            ifp->if_name)) {
                ifp->if_drops++;
                freemsg(mp);
                return;
        }
        ip_send_out(ifp, ours == 2, hop, mp);
}

/*
 * A datagram of ours (an upper stream's, or ICMP's): fill in what IP
 * owns, choose its source if it has none, and send it.
 */
static void
ip_send(mblk_t *mp)
{
        struct ip *ip = (struct ip *)mp->b_rptr;
        size_t hlen = IP_HLEN(ip), len = msgdsize(mp);

        if (ip->ip_src == INADDR_ANY) {
                struct ip_rt *rt;

                if (ip_ours(ip->ip_dst) == 1)
                        ip->ip_src = (ntohl(ip->ip_dst) >> 24) == 127 ?
                            ip_lo.if_addr : ip->ip_dst;
                else if ((rt = ip_route(ip->ip_dst)) != NULL)
                        ip->ip_src = rt->rt_if->if_addr;
                else if (ip->ip_dst == INADDR_BROADCAST && ip_ifs != NULL)
                        ip->ip_src = INADDR_ANY;
        }
        ip->ip_vhl = (uint8_t)(0x40 | (hlen / 4));
        ip->ip_len = htons((uint16_t)len);
        ip->ip_id = htons(ip_nextid++);
        if (ip->ip_ttl == 0)
                ip->ip_ttl = IP_DEFTTL;
        ip->ip_sum = 0;
        ip->ip_sum = htons(in_cksum(mp, hlen));
        /*
         * UDP's and TCP's checksums cover the source, so they are
         * finished here: at offset 6 of UDP's 8-byte header, 16 of
         * TCP's 20.
         */
        if ((ip->ip_p == IPPROTO_UDP || ip->ip_p == IPPROTO_TCP)) {
                size_t off = ip->ip_p == IPPROTO_UDP ? 6 : 16;
                uint8_t proto = ip->ip_p, *th;
                uint16_t sum;

                if (len >= hlen + off + 2 &&
                    pullupmsg(mp, (ssize_t)(hlen + off + 2))) {
                        ip = (struct ip *)mp->b_rptr;
                        th = mp->b_rptr + hlen;
                        /*
                         * Left partial (the folded pseudo-header sum) for
                         * the driver or for us to finish, or summed now.
                         */
                        sum = in_partial(in_pseudo(ip->ip_src, ip->ip_dst,
                            proto, len - hlen));
                        th[off] = (uint8_t)(sum >> 8);
                        th[off + 1] = (uint8_t)sum;
                        mp->b_offload |= MSGO_CKPART;
                        if (!ip_partial_ok(ip->ip_dst))
                                (void)in_cksum_finish(mp, hlen, proto);
                }
        }
        ip_output(mp);
}

/* --- ICMP. --- */

/* A new datagram of len bytes after a 20-byte header to dst, from src. */
static mblk_t *
ip_newdgram(in_addr_t src, in_addr_t dst, uint8_t proto, size_t len)
{
        mblk_t *mp = allocb(IP_MINHLEN + len, BPRI_MED);
        struct ip *ip;

        if (mp == NULL)
                return NULL;
        memset(mp->b_wptr, 0, IP_MINHLEN + len);
        ip = (struct ip *)mp->b_wptr;
        ip->ip_vhl = 0x45;
        ip->ip_p = proto;
        ip->ip_src = src;
        ip->ip_dst = dst;
        mp->b_wptr += IP_MINHLEN + len;
        return mp;
}

/* Whether mp (its header contiguous) is an ICMP error message. */
static int
icmp_iserror(mblk_t *mp)
{
        struct ip *ip = (struct ip *)mp->b_rptr;
        size_t hlen = IP_HLEN(ip);
        uint8_t type;

        if (ip->ip_p != IPPROTO_ICMP)
                return 0;
        if (msgdsize(mp) <= hlen || !pullupmsg(mp, (ssize_t)hlen + 1))
                return 1;               /* nothing to tell: as if one */
        type = mp->b_rptr[hlen];
        return type == ICMP_UNREACH || type == ICMP_SOURCEQUENCH ||
            type == ICMP_REDIRECT || type == ICMP_TIMXCEED ||
            type == ICMP_PARAMPROB;
}

/*
 * Whether an ICMP error may go now: a bucket of ICMP_ERRBURST tokens,
 * one an error, filled at ICMP_ERRRATE a second.
 */
static int
icmp_ratelimit(void)
{
        static uint64_t last;
        static unsigned tokens = ICMP_ERRBURST;
        uint64_t now = lbolt, add = (now - last) * ICMP_ERRRATE / HZ;

        if (add > 0) {
                tokens = add >= ICMP_ERRBURST - tokens ? ICMP_ERRBURST :
                    tokens + (unsigned)add;
                last = now;
        }
        if (tokens == 0)
                return 0;
        tokens--;
        return 1;
}

/*
 * An ICMP error about mp (its header contiguous) to its sender, info
 * (network order) as the message's second word: a redirect's gateway,
 * the next hop's MTU. None about an ICMP error, a fragment but the
 * first, or a datagram not from one host to one host (RFC 1122 3.2.2,
 * RFC 1812 4.3.2.7). It comes from where the datagram went if that was
 * us, else from the address IP chooses toward the sender. And none
 * beyond ICMP_ERRBURST at once, ICMP_ERRRATE a second after (RFC 1812
 * 4.3.2.8), so that a flood brings no flood back. Frees mp.
 */
void
icmp_error(mblk_t *mp, uint8_t type, uint8_t code, uint32_t info)
{
        struct ip *ip = (struct ip *)mp->b_rptr;
        size_t hlen = IP_HLEN(ip), quote = hlen + 8, len = msgdsize(mp);
        in_addr_t src = ip->ip_src, dst = ip->ip_dst;
        struct icmp *ic;
        mblk_t *ep;

        if (len < quote)
                quote = len;
        if (src == INADDR_ANY || ip_classde(src) || ip_ours(src) == 2 ||
            ip_classde(dst) || ip_ours(dst) == 2 ||
            (ntohs(ip->ip_off) & IP_OFFMASK) != 0 || icmp_iserror(mp) ||
            !icmp_ratelimit() || (ep = ip_newdgram(ip_ours(dst) == 1 ?
            dst : INADDR_ANY, src, IPPROTO_ICMP, ICMP_MINLEN + quote)) ==
            NULL) {
                freemsg(mp);
                return;
        }
        ic = (struct icmp *)(ep->b_rptr + IP_MINHLEN);
        ic->icmp_type = type;
        ic->icmp_code = code;
        memcpy((uint8_t *)ic + 4, &info, sizeof(info));
        {
                uint8_t *to = (uint8_t *)ic + ICMP_MINLEN;
                size_t done = 0;

                for (mblk_t *bp = mp; bp != NULL && done < quote;
                    bp = bp->b_cont) {
                        size_t n = MBLKL(bp);

                        if (n > quote - done)
                                n = quote - done;
                        memcpy(to + done, bp->b_rptr, n);
                        done += n;
                }
        }
        freemsg(mp);
        ic->icmp_cksum = htons(in_cksum_buf((uint8_t *)ic,
            ICMP_MINLEN + quote));
        ip_send(ep);
}

/*
 * An ICMP error for us, ic (len bytes, checksum checked), to the
 * transports above of the protocol of the datagram it quotes, as
 * IPCTL_ICMPERR: if that was one of ours, from us, with its header and
 * eight bytes more all there. Source quench (RFC 6633) and redirects
 * are not passed on.
 */
static void
icmp_toupper(const struct icmp *ic, size_t len)
{
        const uint8_t *q = (const uint8_t *)ic + ICMP_MINLEN;
        const struct ip *qip = (const struct ip *)q;
        size_t qlen = len - ICMP_MINLEN, qhlen;
        struct ip_ctl ctl;

        if (ic->icmp_type != ICMP_UNREACH && ic->icmp_type != ICMP_TIMXCEED &&
            ic->icmp_type != ICMP_PARAMPROB)
                return;
        if (qlen < IP_MINHLEN || IP_VERSION(qip) != 4 ||
            (qhlen = IP_HLEN(qip)) < IP_MINHLEN || qlen < qhlen + 8 ||
            ip_ours(qip->ip_src) != 1)
                return;
        ctl.ic_cmd = IPCTL_ICMPERR;
        ctl.ic_arg = (uint32_t)ic->icmp_type << 8 | ic->icmp_code;
        memcpy(&ctl.ic_info, (const uint8_t *)ic + 4, sizeof(ctl.ic_info));
        for (struct ip_upper *iu = ip_uppers; iu != NULL; iu = iu->iu_next) {
                mblk_t *cp, *dp;

                if (iu->iu_proto != qip->ip_p || !canputnext(iu->iu_rq))
                        continue;
                if ((cp = allocb(sizeof(ctl), BPRI_MED)) == NULL)
                        continue;
                if ((dp = allocb(qlen, BPRI_MED)) == NULL) {
                        freeb(cp);
                        continue;
                }
                cp->b_datap->db_type = M_CTL;
                memcpy(cp->b_wptr, &ctl, sizeof(ctl));
                cp->b_wptr += sizeof(ctl);
                memcpy(dp->b_wptr, q, qlen);
                dp->b_wptr += qlen;
                cp->b_cont = dp;
                (void)putnext(iu->iu_rq, cp);
        }
}

/* ICMP for us: answer an echo request, pass errors on. Frees mp. */
static void
icmp_input(mblk_t *mp, int bcast)
{
        mblk_t *nmp = msgpullup(mp, -1);
        struct ip *ip;
        struct icmp *ic;
        size_t hlen, len;

        freemsg(mp);
        if (nmp == NULL)
                return;
        ip = (struct ip *)nmp->b_rptr;
        hlen = IP_HLEN(ip);
        len = MBLKL(nmp) - hlen;
        ic = (struct icmp *)(nmp->b_rptr + hlen);
        if (len >= ICMP_MINLEN && !bcast &&
            in_cksum_buf((uint8_t *)ic, len) == 0 &&
            ic->icmp_type != ICMP_ECHO)
                icmp_toupper(ic, len);
        if (len < ICMP_MINLEN || in_cksum_buf((uint8_t *)ic, len) != 0 ||
            ic->icmp_type != ICMP_ECHO || bcast) {
                freemsg(nmp);
                return;
        }
        /* The reply: the same message back, from where it was sent to. */
        {
                in_addr_t src = ip->ip_dst;

                ip->ip_dst = ip->ip_src;
                ip->ip_src = src;
                ip->ip_ttl = 0;
                ip->ip_off = 0;
                ic->icmp_type = ICMP_ECHOREPLY;
                ic->icmp_cksum = 0;
                ic->icmp_cksum = htons(in_cksum_buf((uint8_t *)ic, len));
        }
        ip_send(nmp);
}

/* --- Input. --- */

/* A datagram for us (header checked): to the upper streams, and ICMP. */
static void
ip_local(mblk_t *mp, int bcast)
{
        struct ip *ip = (struct ip *)mp->b_rptr;
        int proto = ip->ip_p, taken = 0;

        /* A partial checksum never left memory: as good as checked. */
        if ((mp->b_offload & MSGO_CKPART) != 0)
                mp->b_offload = MSGO_CKVALID;
        mp->b_offload &= (unsigned short)~MSGO_TSO;

        for (struct ip_upper *iu = ip_uppers; iu != NULL; iu = iu->iu_next) {
                mblk_t *dp;

                if (iu->iu_proto != proto && iu->iu_proto != IPPROTO_RAW)
                        continue;
                if (iu->iu_proto == proto)
                        taken = 1;      /* raw (255) streams only listen */
                if (iu->iu_deaf)
                        continue;
                if (!canputnext(iu->iu_rq) || (dp = dupmsg(mp)) == NULL)
                        continue;       /* full: dropped */
                (void)putnext(iu->iu_rq, dp);
        }
        if (proto == IPPROTO_ICMP)
                icmp_input(mp, bcast);
        else if (!taken && !bcast)
                icmp_error(mp, ICMP_UNREACH, ICMP_UNREACH_PROTOCOL, 0);
        else
                freemsg(mp);
}

/*
 * A datagram not for us, with forwarding on (RFC 1812 5.2 and 5.3): on
 * toward its destination with its TTL one less, or an ICMP error back
 * (time exceeded, no route, too big to fragment). Never one that came
 * as a link broadcast (group), nor one to or from a martian or from us.
 * When it leaves by the interface it came in on, from a sender on that
 * interface's subnet, a redirect to the better hop as well. Frees mp.
 */
static void
ip_forward(struct ip_if *inif, mblk_t *mp, int group)
{
        struct ip *ip = (struct ip *)mp->b_rptr;
        in_addr_t src = ip->ip_src, dst = ip->ip_dst, hop;
        struct ip_if *out;
        struct ip_rt *rt;
        int needfrag;

        if (group || ip_martian(src) || ip_martian(dst) ||
            ip_ours(src) != 0) {
                inif->if_drops++;
                freemsg(mp);
                return;
        }
        if (ip->ip_ttl <= 1) {
                if (spf_ip4(mp, SPF_IN, -1, inif->if_name))
                        icmp_error(mp, ICMP_TIMXCEED, ICMP_TIMXCEED_INTRANS, 0);
                else
                        goto blocked;
                return;
        }
        if ((rt = ip_route(dst)) == NULL ||
            (rt->rt_if->if_flags & IPIF_LOOPBACK) != 0) {
                if (spf_ip4(mp, SPF_IN, -1, inif->if_name))
                        icmp_error(mp, ICMP_UNREACH, ICMP_UNREACH_HOST, 0);
                else
                        goto blocked;
                return;
        }
        out = rt->rt_if;
        hop = rt->rt_gateway != 0 ? rt->rt_gateway : dst;
        /* A large received TCP segment is cut to fit, not refused. */
        needfrag = msgdsize(mp) > out->if_mtu &&
            (ntohs(ip->ip_off) & IP_DF) != 0 &&
            ((mp->b_offload & MSGO_TSO) == 0 || ip->ip_p != IPPROTO_TCP ||
            (size_t)mp->b_mss + IP_HLEN(ip) + 60 > out->if_mtu);
        if (!spf_ip4_forward(mp, inif->if_ip->il_muxid, inif->if_name,
            out->if_ip->il_muxid, out->if_name, !needfrag))
                goto blocked;
        if (needfrag) {
                icmp_error(mp, ICMP_UNREACH, ICMP_UNREACH_NEEDFRAG,
                    htonl(out->if_mtu));
                return;
        }
        if (out == inif && IP_HLEN(ip) == IP_MINHLEN &&
            (src & inif->if_mask) == (inif->if_addr & inif->if_mask)) {
                mblk_t *cp = copymsg(mp);

                if (cp != NULL)
                        icmp_error(cp, ICMP_REDIRECT, ICMP_REDIRECT_HOST,
                            hop);
        }
        ip->ip_ttl--;
        ip->ip_sum = 0;
        ip->ip_sum = htons(in_cksum(mp, IP_HLEN(ip)));
        ip_send_out(out, 0, hop, mp);
        return;
blocked:
        inif->if_drops++;
        freemsg(mp);
}

/*
 * A datagram from ifp's IPv4 lower stream; group: it came to a link
 * broadcast or multicast address.
 */
static void
ip_input(struct ip_if *ifp, mblk_t *mp, int group)
{
        struct ip *ip;
        size_t hlen, len, have = msgdsize(mp);
        int ours, bcast;

        ifp->if_ipackets++;
        if (!pullupmsg(mp, IP_MINHLEN))
                goto bad;
        ip = (struct ip *)mp->b_rptr;
        hlen = IP_HLEN(ip);
        if (IP_VERSION(ip) != 4 || hlen < IP_MINHLEN ||
            (hlen > IP_MINHLEN && !pullupmsg(mp, (ssize_t)hlen)))
                goto bad;
        ip = (struct ip *)mp->b_rptr;
        len = ntohs(ip->ip_len);
        if (in_cksum(mp, hlen) != 0 || len < hlen || len > have)
                goto bad;
        if (len < have)
                (void)adjmsg(mp, -(ssize_t)(have - len));
        ours = ip_ours(ip->ip_dst);
        if (ours == 0 && (ifp->if_flags & IPIF_BROADCAST) != 0 &&
            ip->ip_dst == (ifp->if_addr | ~ifp->if_mask))
                ours = 2;
        if (ours == 0) {
                if (ip_forwarding)
                        ip_forward(ifp, mp, group);
                else
                        freemsg(mp);
                return;
        }
        bcast = ours == 2;
        if ((ntohs(ip->ip_off) & (IP_MF | IP_OFFMASK)) != 0 &&
            (mp = ip_reass(ifp, mp, &bcast)) == NULL)
                return;         /* held, or dropped */
        if (spf_ip4(mp, SPF_IN, bcast || group ? -1 : ifp->if_ip->il_muxid,
            ifp->if_name))
                ip_local(mp, bcast);
        else {
                ifp->if_drops++;
                freemsg(mp);
        }
        return;
bad:
        ifp->if_ierrors++;
        freemsg(mp);
}

/* --- Interfaces. --- */

static void
ip_dlpi_send(struct ip_lower *il, const void *prim, size_t len)
{
        mblk_t *mp = allocb(len, BPRI_HI);

        if (mp == NULL)
                return;
        mp->b_datap->db_type = M_PROTO;
        memcpy(mp->b_wptr, prim, len);
        mp->b_wptr += len;
        (void)putnext(il->il_wq, mp);
}

static void
ip_unbind(struct ip_lower *il)
{
        dl_unbind_req_t req = { DL_UNBIND_REQ };

        ip_dlpi_send(il, &req, sizeof(req));
}

/*
 * Take the interface away: its routes, its ARP cache, and its lowers,
 * which are unbound unless one is gone (gone). An IP_IFATTACH still
 * waiting is refused.
 */
static void
ip_if_detach(struct ip_if *ifp, struct ip_lower *gone)
{
        struct ip_if **link;

        if (ifp->if_attaching == 0)
                arp_stop(ifp);
        ip_reass_flush(ifp);
        ip_route_purge(ifp, 0);
        if (ifp->if_ioc != NULL) {
                miocnak(ifp->if_iocq, ifp->if_ioc, 0, EIO);
                ifp->if_ioc = NULL;
        }
        for (int i = 0; i < 2; i++) {
                struct ip_lower *il = i == 0 ? ifp->if_ip : ifp->if_arp;

                if (il == NULL)
                        continue;
                il->il_if = NULL;
                il->il_kind = 0;
                if (il != gone)
                        ip_unbind(il);
        }
        for (link = &ip_ifs; *link != NULL; link = &(*link)->if_next)
                if (*link == ifp) {
                        *link = ifp->if_next;
                        break;
                }
        kmem_free(ifp, sizeof(*ifp));
}

/* One acknowledgement more of the three IP_IFATTACH waits for. */
static void
ip_attach_step(struct ip_if *ifp)
{
        if (ifp->if_attaching == 0 || --ifp->if_attaching != 0)
                return;
        ifp->if_flags |= IPIF_BROADCAST | IPIF_RUNNING;
        arp_start(ifp);
        if (ifp->if_ioc != NULL) {
                miocack(ifp->if_iocq, ifp->if_ioc, 0, 0);
                ifp->if_ioc = NULL;
        }
}

/* A DLPI primitive from a lower stream. Frees mp. */
void
ip_dlpi(struct ip_lower *il, mblk_t *mp)
{
        struct ip_if *ifp = il->il_if;
        t_uscalar_t prim;

        if (MBLKL(mp) < sizeof(prim)) {
                freemsg(mp);
                return;
        }
        memcpy(&prim, mp->b_rptr, sizeof(prim));
        switch (prim) {
        case DL_UNITDATA_IND:
                if (ifp != NULL && ifp->if_attaching == 0 &&
                    mp->b_cont != NULL) {
                        dl_unitdata_ind_t ind;
                        mblk_t *dp = mp->b_cont;

                        memset(&ind, 0, sizeof(ind));
                        memcpy(&ind, mp->b_rptr, MBLKL(mp) < sizeof(ind) ?
                            MBLKL(mp) : sizeof(ind));
                        mp->b_cont = NULL;
                        freeb(mp);
                        if (il->il_kind == IL_IP)
                                ip_input(ifp, dp, ind.dl_group_address != 0);
                        else
                                arp_input(ifp, dp);
                        return;
                }
                break;
        case DL_PHYS_ADDR_ACK:
                if (ifp != NULL && MBLKL(mp) >= sizeof(dl_phys_addr_ack_t)) {
                        dl_phys_addr_ack_t ack;

                        memcpy(&ack, mp->b_rptr, sizeof(ack));
                        if (ack.dl_addr_length == IP_HWADDRLEN &&
                            ack.dl_addr_offset + IP_HWADDRLEN <= MBLKL(mp))
                                memcpy(ifp->if_hwaddr, mp->b_rptr +
                                    ack.dl_addr_offset, IP_HWADDRLEN);
                        ip_attach_step(ifp);
                }
                break;
        case DL_BIND_ACK:
                if (ifp != NULL)
                        ip_attach_step(ifp);
                break;
        case DL_OFFLOAD_ACK:
                if (ifp != NULL && MBLKL(mp) >= sizeof(dl_offload_ack_t)) {
                        dl_offload_ack_t ack;

                        memcpy(&ack, mp->b_rptr, sizeof(ack));
                        ifp->if_offload = ack.dl_flags &
                            (DL_OFFLOAD_CSUM4 | DL_OFFLOAD_TSO4);
                        if ((ifp->if_offload & DL_OFFLOAD_CSUM4) == 0)
                                ifp->if_offload = 0;
                        ifp->if_tso_max = ack.dl_tso_max;
                        ip_attach_step(ifp);
                }
                break;
        case DL_ERROR_ACK:
                if (ifp != NULL && ifp->if_attaching != 0) {
                        dl_error_ack_t err;

                        /* A provider without offloads: none, not failure. */
                        memset(&err, 0, sizeof(err));
                        memcpy(&err, mp->b_rptr, MBLKL(mp) < sizeof(err) ?
                            MBLKL(mp) : sizeof(err));
                        if (err.dl_error_primitive == DL_OFFLOAD_REQ)
                                ip_attach_step(ifp);
                        else
                                ip_if_detach(ifp, NULL);
                }
                break;
        case DL_UDERROR_IND:
                if (ifp != NULL)
                        ifp->if_drops++;
                break;
        default:
                break;                  /* DL_OK_ACK and the rest */
        }
        freemsg(mp);
}

static struct ip_lower *
ip_lower_bymux(int muxid)
{
        for (struct ip_lower *il = ip_lowers; il != NULL; il = il->il_next)
                if (il->il_muxid == muxid)
                        return il;
        return NULL;
}

static int
ip_ifattach(queue_t *q, mblk_t *mp, const struct ip_ifattach *ia)
{
        struct ip_lower *ipl = ip_lower_bymux(ia->ia_ipmux);
        struct ip_lower *arpl = ip_lower_bymux(ia->ia_arpmux);
        dl_phys_addr_req_t phys = { DL_PHYS_ADDR_REQ, DL_CURR_PHYS_ADDR };
        dl_bind_req_t bind;
        struct ip_if *ifp;

        if (ia->ia_name[0] == '\0' ||
            !strnlen_ok(ia->ia_name, sizeof(ia->ia_name)))
                return EINVAL;
        if (ip_if_byname(ia->ia_name) != NULL)
                return EEXIST;
        if (ipl == NULL || arpl == NULL || ipl == arpl ||
            ipl->il_if != NULL || arpl->il_if != NULL)
                return EINVAL;
        if ((ifp = kmem_zalloc(sizeof(*ifp), KM_NOSLEEP)) == NULL)
                return ENOMEM;
        memcpy(ifp->if_name, ia->ia_name, sizeof(ifp->if_name));
        ifp->if_mtu = IP_ETHERMTU;
        ifp->if_ip = ipl;
        ifp->if_arp = arpl;
        ipl->il_if = arpl->il_if = ifp;
        ipl->il_kind = IL_IP;
        arpl->il_kind = IL_ARP;
        ifp->if_attaching = 4;  /* the address, two binds, the offloads */
        ifp->if_ioc = mp;
        ifp->if_iocq = q;
        ifp->if_next = ip_ifs;
        ip_ifs = ifp;

        ip_dlpi_send(ipl, &phys, sizeof(phys));
        memset(&bind, 0, sizeof(bind));
        bind.dl_primitive = DL_BIND_REQ;
        bind.dl_service_mode = DL_CLDLS;
        bind.dl_sap = ETHERTYPE_IP;
        ip_dlpi_send(ipl, &bind, sizeof(bind));
        bind.dl_sap = ETHERTYPE_ARP;
        ip_dlpi_send(arpl, &bind, sizeof(bind));
        {
                dl_offload_req_t off = { DL_OFFLOAD_REQ };

                ip_dlpi_send(ipl, &off, sizeof(off));
        }
        return 0;
}

static int
ip_ifaddr(const struct ip_ifaddr *ifa)
{
        struct ip_if *ifp = ip_if_byname(ifa->ifa_name);
        int error;

        if (ifp == NULL)
                return ENXIO;
        if (ifp->if_attaching != 0)
                return EBUSY;
        if ((ifp->if_flags & IPIF_LOOPBACK) != 0)
                return EPERM;
        if (!strnlen_ok(ifa->ifa_name, sizeof(ifa->ifa_name)))
                return EINVAL;
        /* Address 0: take the address away, and every route by it. */
        if (ifa->ifa_addr == INADDR_ANY) {
                if (ifa->ifa_mask != 0)
                        return EINVAL;
                ip_route_purge(ifp, 0);
                arp_stop(ifp);
                ip_reass_flush(ifp);
                ifp->if_addr = 0;
                ifp->if_mask = 0;
                ifp->if_flags &= ~IPIF_UP;
                return 0;
        }
        if (!ip_maskok(ifa->ifa_mask))
                return EINVAL;
        ip_route_purge(ifp, 1);
        arp_stop(ifp);
        ifp->if_addr = ifa->ifa_addr;
        ifp->if_mask = ifa->ifa_mask;
        arp_start(ifp);
        if ((error = ip_route_add(ifp->if_addr, ifp->if_mask, 0, ifp)) != 0)
                return error;
        ifp->if_flags |= IPIF_UP;
        return 0;
}

static int
ip_routeadd(const struct ip_route *r)
{
        struct ip_if *ifp = NULL;

        if ((r->rt_dst & ~r->rt_mask) != 0)
                return EINVAL;
        if (r->rt_ifname[0] != '\0') {
                if (!strnlen_ok(r->rt_ifname, sizeof(r->rt_ifname)) ||
                    (ifp = ip_if_byname(r->rt_ifname)) == NULL)
                        return ENXIO;
        } else if (r->rt_gateway != 0) {
                struct ip_rt *via = ip_route(r->rt_gateway);

                if (via == NULL || via->rt_gateway != 0)
                        return ENETUNREACH;
                ifp = via->rt_if;
        } else {
                return EINVAL;
        }
        return ip_route_add(r->rt_dst, r->rt_mask, r->rt_gateway, ifp);
}

static int
ip_routedel(const struct ip_route *r)
{
        for (struct ip_rt **link = &ip_routes; *link != NULL;
            link = &(*link)->rt_next) {
                struct ip_rt *rt = *link;

                if (rt->rt_dst != r->rt_dst || rt->rt_mask != r->rt_mask ||
                    (r->rt_gateway != 0 && rt->rt_gateway != r->rt_gateway))
                        continue;
                if (rt->rt_if == &ip_lo)
                        return EPERM;
                *link = rt->rt_next;
                kmem_free(rt, sizeof(*rt));
                return 0;
        }
        return ESRCH;
}

/* The lists: up to room records into buf; the number there are. */
static int
ip_iflist(struct ip_ifinfo *buf, int room)
{
        int n = 0;

        for (struct ip_if *ifp = ip_ifs; ifp != NULL; ifp = ifp->if_next, n++) {
                struct ip_ifinfo *ii = &buf[n];

                if (n >= room)
                        continue;
                memset(ii, 0, sizeof(*ii));
                memcpy(ii->ii_name, ifp->if_name, sizeof(ii->ii_name));
                ii->ii_addr = ifp->if_addr;
                ii->ii_mask = ifp->if_mask;
                ii->ii_flags = ifp->if_flags;
                ii->ii_mtu = ifp->if_mtu;
                if ((ifp->if_flags & IPIF_LOOPBACK) == 0) {
                        memcpy(ii->ii_hwaddr, ifp->if_hwaddr, IP_HWADDRLEN);
                        ii->ii_hwlen = IP_HWADDRLEN;
                }
                ii->ii_ipackets = ifp->if_ipackets;
                ii->ii_opackets = ifp->if_opackets;
                ii->ii_ierrors = ifp->if_ierrors;
                ii->ii_drops = ifp->if_drops;
        }
        return n;
}

static int
ip_routelist(struct ip_route *buf, int room)
{
        int n = 0;

        for (struct ip_rt *rt = ip_routes; rt != NULL; rt = rt->rt_next, n++) {
                if (n >= room)
                        continue;
                memset(&buf[n], 0, sizeof(buf[n]));
                buf[n].rt_dst = rt->rt_dst;
                buf[n].rt_mask = rt->rt_mask;
                buf[n].rt_gateway = rt->rt_gateway;
                memcpy(buf[n].rt_ifname, rt->rt_if->if_name,
                    sizeof(buf[n].rt_ifname));
        }
        return n;
}

/* --- The streams. --- */

static int
ip_open(queue_t *q, dev_t *devp __unused, int flag __unused, int sflag,
    struct cred *cr __unused)
{
        struct ip_upper *iu;
        struct stroptions *opts;
        mblk_t *so;

        if (sflag != CLONEOPEN)
                return ENXIO;
        if (!ip_ready)
                ip_init();
        iu = kmem_zalloc(sizeof(*iu), KM_SLEEP);
        iu->iu_rq = q;
        iu->iu_proto = -1;
        iu->iu_next = ip_uppers;
        ip_uppers = iu;
        q->q_ptr = WR(q)->q_ptr = iu;
        /* Datagrams: one per read, the rest of a long one discarded. */
        if ((so = allocb(sizeof(*opts), BPRI_MED)) != NULL) {
                so->b_datap->db_type = M_SETOPTS;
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
ip_close(queue_t *q, int flag __unused, struct cred *cr __unused)
{
        struct ip_upper *iu = q->q_ptr, **link;

        for (link = &ip_uppers; *link != NULL; link = &(*link)->iu_next)
                if (*link == iu) {
                        *link = iu->iu_next;
                        break;
                }
        /* An IP_IFATTACH of this stream's goes on, unanswered. */
        for (struct ip_if *ifp = ip_ifs; ifp != NULL; ifp = ifp->if_next)
                if (ifp->if_iocq == WR(q)) {
                        if (ifp->if_ioc != NULL)
                                freemsg(ifp->if_ioc);
                        ifp->if_ioc = NULL;
                        ifp->if_iocq = NULL;
                }
        kmem_free(iu, sizeof(*iu));
        q->q_ptr = WR(q)->q_ptr = NULL;
        return 0;
}

/* An ioctl's data, in one block of at least need bytes; NULL if not. */
static void *
ip_iocdata(mblk_t *mp, size_t need)
{
        struct iocblk *ioc = (struct iocblk *)mp->b_rptr;

        if (ioc->ioc_count < need || mp->b_cont == NULL ||
            !pullupmsg(mp->b_cont, -1) || MBLKL(mp->b_cont) < need)
                return NULL;
        return mp->b_cont->b_rptr;
}

/* Answer a list ioctl: records of size into a block of the room asked. */
static void
ip_listioc(queue_t *q, mblk_t *mp, size_t size,
    int (*fill)(void *, int))
{
        struct iocblk *ioc = (struct iocblk *)mp->b_rptr;
        int room = (int)(ioc->ioc_count / size), n;
        mblk_t *dp = room > 0 ? allocb((size_t)room * size, BPRI_MED) : NULL;

        if (room > 0 && dp == NULL) {
                miocnak(q, mp, 0, ENOSR);
                return;
        }
        n = fill(dp != NULL ? dp->b_wptr : NULL, room);
        if (dp != NULL)
                dp->b_wptr += (size_t)(n < room ? n : room) * size;
        if (mp->b_cont != NULL)
                freemsg(mp->b_cont);
        mp->b_cont = dp;
        miocack(q, mp, dp != NULL ? MBLKL(dp) : 0, n);
}

static int
fill_ifs(void *buf, int room)
{
        return ip_iflist(buf, room);
}

static int
fill_routes(void *buf, int room)
{
        return ip_routelist(buf, room);
}

static int
fill_arp(void *buf, int room)
{
        return arp_list(buf, room);
}

static void
ip_ioctl(queue_t *q, mblk_t *mp)
{
        struct iocblk *ioc = (struct iocblk *)mp->b_rptr;
        struct ip_upper *iu = q->q_ptr;
        int root = ioc->ioc_cr != NULL && CRED_ISROOT(ioc->ioc_cr);
        int error = 0;
        void *data;

        if (ioc->ioc_count == TRANSPARENT) {
                miocnak(q, mp, 0, EINVAL);
                return;
        }
        switch (ioc->ioc_cmd) {
        case SPF_REPLACE2:
                if (!root)
                        error = EPERM;
                else if (ioc->ioc_count != sizeof(struct spf_config2) ||
                    (data = ip_iocdata(mp, sizeof(struct spf_config2))) == NULL)
                        error = EINVAL;
                else
                        error = spf_replace2(data);
                break;
        case SPF_STATUS2:
                if (!root) {
                        error = EPERM;
                } else if (ioc->ioc_count != sizeof(struct spf_status2) ||
                    (data = ip_iocdata(mp, sizeof(struct spf_status2))) == NULL) {
                        error = EINVAL;
                } else {
                        spf_status2(data);
                        miocack(q, mp, sizeof(struct spf_status2), 0);
                        return;
                }
                break;
        case SPF_REPLACE:
                if (!root)
                        error = EPERM;
                else if (ioc->ioc_count != sizeof(struct spf_config) ||
                    (data = ip_iocdata(mp, sizeof(struct spf_config))) == NULL)
                        error = EINVAL;
                else
                        error = spf_replace(data);
                break;
        case SPF_STATUS:
                if (!root) {
                        error = EPERM;
                } else if (ioc->ioc_count != sizeof(struct spf_status) ||
                    (data = ip_iocdata(mp, sizeof(struct spf_status))) == NULL) {
                        error = EINVAL;
                } else {
                        error = spf_status(data);
                        if (error == 0) {
                                miocack(q, mp, sizeof(struct spf_status), 0);
                                return;
                        }
                }
                break;
        case I_LINK:
        case I_PLINK: {
                struct linkblk *lb = ip_iocdata(mp, sizeof(*lb));
                struct ip_lower *il;

                if (lb == NULL || (il = kmem_zalloc(sizeof(*il),
                    KM_NOSLEEP)) == NULL) {
                        error = lb == NULL ? EINVAL : ENOMEM;
                        break;
                }
                il->il_wq = lb->l_qbot;
                il->il_muxid = lb->l_index;
                il->il_next = ip_lowers;
                ip_lowers = il;
                break;
        }
        case I_UNLINK:
        case I_PUNLINK: {
                struct linkblk *lb = ip_iocdata(mp, sizeof(*lb));
                struct ip_lower **link, *il = NULL;

                if (lb == NULL) {
                        error = EINVAL;
                        break;
                }
                for (link = &ip_lowers; *link != NULL;
                    link = &(*link)->il_next)
                        if ((*link)->il_muxid == lb->l_index) {
                                il = *link;
                                *link = il->il_next;
                                break;
                        }
                if (il == NULL) {
                        error = EINVAL;
                        break;
                }
                if (il->il_if != NULL)
                        ip_if_detach(il->il_if, il);
                kmem_free(il, sizeof(*il));
                break;
        }
        case IP_IFATTACH:
                if (!root) {
                        error = EPERM;
                } else if ((data = ip_iocdata(mp,
                    sizeof(struct ip_ifattach))) == NULL) {
                        error = EINVAL;
                } else if ((error = ip_ifattach(q, mp, data)) == 0) {
                        return;         /* answered when the binds are */
                }
                break;
        case IP_IFADDR:
                if (!root)
                        error = EPERM;
                else if ((data = ip_iocdata(mp,
                    sizeof(struct ip_ifaddr))) == NULL)
                        error = EINVAL;
                else
                        error = ip_ifaddr(data);
                break;
        case IP_ROUTEADD:
        case IP_ROUTEDEL:
                if (!root)
                        error = EPERM;
                else if ((data = ip_iocdata(mp,
                    sizeof(struct ip_route))) == NULL)
                        error = EINVAL;
                else if (ioc->ioc_cmd == IP_ROUTEADD)
                        error = ip_routeadd(data);
                else
                        error = ip_routedel(data);
                break;
        case IP_SETFORWARD: {
                int32_t on;

                if (!root) {
                        error = EPERM;
                } else if ((data = ip_iocdata(mp, sizeof(on))) == NULL) {
                        error = EINVAL;
                } else {
                        memcpy(&on, data, sizeof(on));
                        if (on != 0 && on != 1)
                                error = EINVAL;
                        else
                                ip_forwarding = on;
                }
                break;
        }
        case IP_GETFORWARD:
                if (mp->b_cont != NULL) {
                        freemsg(mp->b_cont);
                        mp->b_cont = NULL;
                }
                miocack(q, mp, 0, ip_forwarding);
                return;
        case IP_IFLIST:
                ip_listioc(q, mp, sizeof(struct ip_ifinfo), fill_ifs);
                return;
        case IP_ROUTELIST:
                ip_listioc(q, mp, sizeof(struct ip_route), fill_routes);
                return;
        case IP_ARPLIST:
                ip_listioc(q, mp, sizeof(struct ip_arpinfo), fill_arp);
                return;
        case IP_BINDPROTO: {
                int32_t proto;

                if (!root) {
                        error = EPERM;
                        break;
                }
                if ((data = ip_iocdata(mp, sizeof(proto))) == NULL) {
                        error = EINVAL;
                        break;
                }
                memcpy(&proto, data, sizeof(proto));
                if (proto <= 0 || proto > 255)
                        error = EINVAL;
                else
                        iu->iu_proto = proto;
                break;
        }
        case IP_DEAF: {
                int32_t on;

                /* Anyone's, on their own stream: it only gives up. */
                if ((data = ip_iocdata(mp, sizeof(on))) == NULL) {
                        error = EINVAL;
                        break;
                }
                memcpy(&on, data, sizeof(on));
                if (on != 1)
                        error = EINVAL;
                else
                        iu->iu_deaf = 1;
                break;
        }
        default:
                error = EINVAL;
                break;
        }
        if (error != 0) {
                miocnak(q, mp, 0, error);
                return;
        }
        if (mp->b_cont != NULL) {
                freemsg(mp->b_cont);
                mp->b_cont = NULL;
        }
        miocack(q, mp, 0, 0);
}

/* A datagram from an upper stream. */
static void
ip_usend(queue_t *q, mblk_t *mp)
{
        struct ip_upper *iu = q->q_ptr;
        struct ip *ip;
        size_t hlen, len = msgdsize(mp);

        if (iu->iu_proto < 0 || len < IP_MINHLEN || len > IP_MAXPACKET ||
            !pullupmsg(mp, IP_MINHLEN)) {
                freemsg(mp);
                return;
        }
        ip = (struct ip *)mp->b_rptr;
        hlen = IP_HLEN(ip);
        if (IP_VERSION(ip) != 4 || hlen < IP_MINHLEN || hlen > len ||
            (hlen > IP_MINHLEN && !pullupmsg(mp, (ssize_t)hlen))) {
                freemsg(mp);
                return;
        }
        ip = (struct ip *)mp->b_rptr;
        if (iu->iu_proto != IPPROTO_RAW && ip->ip_p != iu->iu_proto) {
                freemsg(mp);
                return;
        }
        ip_send(mp);
}

/* An M_CTL from a transport above (struct ip_ctl). */
static void
ip_uctl(mblk_t *mp)
{
        struct ip_ctl ic;
        mblk_t *dp = mp->b_cont;

        if (MBLKL(mp) < sizeof(ic) || dp == NULL) {
                freemsg(mp);
                return;
        }
        memcpy(&ic, mp->b_rptr, sizeof(ic));
        mp->b_cont = NULL;
        freeb(mp);
        if (ic.ic_cmd == IPCTL_UNREACH && pullupmsg(dp, IP_MINHLEN) &&
            IP_HLEN((struct ip *)dp->b_rptr) >= IP_MINHLEN &&
            pullupmsg(dp, (ssize_t)IP_HLEN((struct ip *)dp->b_rptr)) &&
            ip_ours(((struct ip *)dp->b_rptr)->ip_dst) == 1)
                icmp_error(dp, ICMP_UNREACH, (uint8_t)ic.ic_arg, 0);
        else
                freemsg(dp);
}

static int
ip_uwput(queue_t *q, mblk_t *mp)
{
        switch (DB_TYPE(mp)) {
        case M_DATA: {
                uint64_t start = NP_START(ip_output);

                ip_usend(q, mp);
                NP_END(ip_output, start);
                return 0;
        }
        case M_CTL:
                ip_uctl(mp);
                return 0;
        case M_IOCTL:
                ip_ioctl(q, mp);
                return 0;
        case M_FLUSH:
                if ((*mp->b_rptr & FLUSHR) != 0) {
                        *mp->b_rptr &= ~FLUSHW;
                        qreply(q, mp);
                } else {
                        freemsg(mp);
                }
                return 0;
        default:
                freemsg(mp);
                return 0;
        }
}

/* Up from a lower (DLPI) stream. */
static int
ip_lrput(queue_t *q, mblk_t *mp)
{
        struct ip_lower *il;

        switch (DB_TYPE(mp)) {
        case M_PROTO:
        case M_PCPROTO:
                for (il = ip_lowers; il != NULL; il = il->il_next)
                        if (il->il_wq == WR(q))
                                break;
                if (il == NULL)
                        freemsg(mp);
                else {
                        uint64_t start = NP_START(ip_input);

                        ip_dlpi(il, mp);
                        NP_END(ip_input, start);
                }
                return 0;
        case M_FLUSH:
                if ((*mp->b_rptr & FLUSHW) != 0) {
                        *mp->b_rptr &= ~FLUSHR;
                        qreply(q, mp);
                } else {
                        freemsg(mp);
                }
                return 0;
        default:
                freemsg(mp);
                return 0;
        }
}

static int
ip_lwput(queue_t *q, mblk_t *mp)
{
        (void)putnext(q, mp);
        return 0;
}
