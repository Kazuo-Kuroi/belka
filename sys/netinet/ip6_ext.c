/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/* IPv6 extension headers and bounded reassembly within the IP module syncq. */

#include <sys/kmem.h>
#include <sys/param.h>
#include <sys/systm.h>

#include <netinet/ip6_ext.h>
#include <netinet/in.h>

#define IP6_NH_HOP      0
#define IP6_NH_ROUTE    43
#define IP6_NH_NONE     59
#define IP6_NH_DEST     60
#define IP6_MAX_EXT     16
#define IP6_ICMP_HLEN   8
#define IP6_REASS_LIFE  (60 * HZ)
#define IP6_REASS_NQ    32
#define IP6_REASS_NFRAG 64
#define IP6_REASS_BYTES (256 * 1024)

struct ip6_piece {
        struct ip6_piece *ip_next;
        size_t           ip_off;
        size_t           ip_len;
        uint8_t          ip_data[];
};

struct ip6_frag_queue {
        struct ip6_frag_queue *iq_next;
        struct ip6_piece *iq_pieces;
        uint8_t          iq_addr[32];
        uint8_t          iq_id[4];
        uint64_t         iq_until;
        uint8_t         *iq_header;
        size_t           iq_hlen;
        size_t           iq_previous;
        uint8_t          iq_proto;
        uint8_t          iq_icmp;
        uint8_t          iq_upper;
        size_t           iq_end;
        size_t           iq_right;
        size_t           iq_have;
        unsigned int     iq_count;
        int              iq_poisoned;
};

static unsigned int ip6_reass_queues;
static size_t ip6_reass_bytes;

static void
ip6_parameter(struct ip6_walk *walk, uint8_t code, size_t pointer,
    int multicast)
{
        if (!walk->iw_error) {
                walk->iw_error = 1;
                walk->iw_code = code;
                walk->iw_pointer = pointer;
                walk->iw_multicast = multicast;
        }
}

/* Walk TLVs in order. Pad1 has no length octet. */
static int
ip6_options(const uint8_t *ip, size_t off, size_t end, struct ip6_walk *walk)
{
        while (off < end) {
                unsigned int type = ip[off], action = type >> 6;
                size_t n = 1;

                if (type != 0) {
                        if (end - off < 2)
                                return 0;
                        n = 2 + (size_t)ip[off + 1];
                        if (n > end - off)
                                return 0;
                }
                if (!walk->iw_error) {
                        if (action == 1 || (action == 3 && ip[24] == 0xff))
                                return 0;
                        if (action >= 2)
                                ip6_parameter(walk, 2, off, action == 2);
                }
                off += n;
        }
        return 1;
}

/*
 * The packet has a checked base header and a contiguous declared length.
 * A first fragment must carry the complete chain through the supported
 * upper-layer header. For a later fragment, bytes after Fragment are opaque.
 */
enum ip6_walk_result
ip6_walk_headers(const uint8_t *ip, size_t end, struct ip6_walk *walk)
{
        size_t off = IP6_BASELEN, prev = 6;
        unsigned int proto = ip[prev];
        enum ip6_walk_result result = IP6_WALK_UPPER;

        memset(walk, 0, sizeof(*walk));
        for (unsigned int count = 0; count <= IP6_MAX_EXT; count++) {
                size_t len;

                switch (proto) {
                case IP6_NH_HOP:
                case IP6_NH_DEST:
                case IP6_NH_ROUTE:
                        if (end - off < 8 ||
                            (proto == IP6_NH_HOP && off != IP6_BASELEN))
                                return IP6_WALK_DROP;
                        len = ((size_t)ip[off + 1] + 1) * 8;
                        if (len > end - off)
                                return IP6_WALK_DROP;
                        if (proto == IP6_NH_ROUTE) {
                                if (ip[off + 3] != 0) /* Segments Left */
                                        ip6_parameter(walk, 0, off + 2, 0);
                        } else if (!ip6_options(ip, off + 2, off + len,
                            walk)) {
                                return IP6_WALK_DROP;
                        }
                        break;
                case IP6_NH_FRAG: {
                        unsigned int bits;

                        if (walk->iw_fragment != 0 || end - off < IP6_FRAGLEN)
                                return IP6_WALK_DROP;
                        len = IP6_FRAGLEN;
                        walk->iw_fragment = off;
                        walk->iw_previous = prev;
                        bits = (unsigned int)ip[off + 2] << 8 | ip[off + 3];
                        if ((bits & 0xfff8) != 0)
                                return IP6_WALK_FRAGMENT;
                        if ((bits & 1) != 0)
                                result = IP6_WALK_FRAGMENT;
                        break;
                }
                case IP6_NH_NONE:
                        return IP6_WALK_DROP;
                default:
                        if (result == IP6_WALK_FRAGMENT) {
                                if (proto == IPPROTO_TCP) {
                                        if (end - off < IP6_TCP_HLEN)
                                                return IP6_WALK_DROP;
                                        len = (size_t)(ip[off + 12] >> 4) * 4;
                                        if (len < IP6_TCP_HLEN || len > end - off)
                                                return IP6_WALK_DROP;
                                } else if ((proto != IP6_NH_ICMP &&
                                    proto != IPPROTO_UDP) ||
                                    end - off < IP6_ICMP_HLEN) {
                                        return IP6_WALK_DROP;
                                }
                        }
                        walk->iw_proto = proto;
                        walk->iw_upper = off;
                        return result;
                }
                prev = off;
                proto = ip[off];
                off += len;
        }
        return IP6_WALK_DROP;
}

static void
ip6_reass_clear(struct ip6_frag_queue *q)
{
        while (q->iq_pieces != NULL) {
                struct ip6_piece *p = q->iq_pieces;
                size_t bytes = sizeof(*p) + p->ip_len;

                q->iq_pieces = p->ip_next;
                ip6_reass_bytes -= bytes;
                kmem_free(p, bytes);
        }
        if (q->iq_header != NULL) {
                size_t bytes = q->iq_hlen + IP6_FRAGLEN;

                ip6_reass_bytes -= bytes;
                kmem_free(q->iq_header, bytes);
                q->iq_header = NULL;
        }
}

static void
ip6_reass_remove(struct ip6_frag_queue **link)
{
        struct ip6_frag_queue *q = *link;

        *link = q->iq_next;
        ip6_reass_clear(q);
        ip6_reass_queues--;
        kmem_free(q, sizeof(*q));
}

static void
ip6_reass_timeout(const struct ip6_frag_queue *q, ip6_reass_timeout_fn notify,
    void *arg)
{
        uint8_t quote[IP6_ERROR_QUOTE];
        size_t hlen, len;

        if (q->iq_header == NULL ||
            (q->iq_upper == IP6_NH_ICMP && q->iq_icmp < 128))
                return;
        hlen = q->iq_hlen + IP6_FRAGLEN;
        if (hlen >= sizeof(quote)) {
                memcpy(quote, q->iq_header, sizeof(quote));
                notify(arg, quote, sizeof(quote));
                return;
        }
        len = q->iq_pieces->ip_len;
        if (len > sizeof(quote) - hlen)
                len = sizeof(quote) - hlen;
        memcpy(quote, q->iq_header, hlen);
        memcpy(quote + hlen, q->iq_pieces->ip_data, len);
        notify(arg, quote, hlen + len);
}

int
ip6_reass_expire(struct ip6_reassembly *ir, ip6_reass_timeout_fn notify,
    void *arg)
{
        struct ip6_frag_queue **link = &ir->ir_head;
        uint64_t now = lbolt;

        while (*link != NULL) {
                if ((*link)->iq_until <= now) {
                        ip6_reass_timeout(*link, notify, arg);
                        ip6_reass_remove(link);
                } else {
                        link = &(*link)->iq_next;
                }
        }
        return ir->ir_head != NULL;
}

void
ip6_reass_flush(struct ip6_reassembly *ir)
{
        while (ir->ir_head != NULL)
                ip6_reass_remove(&ir->ir_head);
}

static mblk_t *
ip6_reass_join(const struct ip6_frag_queue *q)
{
        mblk_t *mp = allocb(q->iq_hlen + q->iq_end, BPRI_MED);
        size_t plen = q->iq_hlen - IP6_BASELEN + q->iq_end;

        if (mp == NULL)
                return NULL;
        memcpy(mp->b_wptr, q->iq_header, q->iq_hlen);
        mp->b_wptr[4] = plen >> 8;
        mp->b_wptr[5] = plen & 0xff;
        mp->b_wptr[q->iq_previous] = q->iq_proto;
        for (const struct ip6_piece *p = q->iq_pieces; p != NULL;
            p = p->ip_next)
                memcpy(mp->b_wptr + q->iq_hlen + p->ip_off,
                    p->ip_data, p->ip_len);
        mp->b_wptr += q->iq_hlen + q->iq_end;
        return mp;
}

/* The caller owns ip; this queue stores only private copies of its bytes. */
mblk_t *
ip6_reass_input(struct ip6_reassembly *ir, const uint8_t *ip, size_t end,
    const struct ip6_walk *walk)
{
        size_t hlen = walk->iw_fragment, len = end - hlen - IP6_FRAGLEN;
        const uint8_t *frag = ip + hlen;
        unsigned int bits = (unsigned int)frag[2] << 8 | frag[3];
        size_t off = bits & 0xfff8, right = off + len;
        int more = (bits & 1) != 0;
        struct ip6_frag_queue **link, *q;
        struct ip6_piece **place, *prev = NULL, *p;
        size_t header_bytes = hlen + IP6_FRAGLEN;
        size_t need = sizeof(*p) + len + (off == 0 ? header_bytes : 0);
        mblk_t *mp;

        if (len == 0 || (more && (len & 7) != 0) ||
            right > UINT16_MAX ||
            (off == 0 && right > UINT16_MAX - (hlen - IP6_BASELEN)))
                return NULL;
        for (link = &ir->ir_head; (q = *link) != NULL; link = &q->iq_next)
                if (memcmp(q->iq_addr, ip + 8, sizeof(q->iq_addr)) == 0 &&
                    memcmp(q->iq_id, frag + 4, sizeof(q->iq_id)) == 0)
                        break;
        if (q == NULL) {
                if (ip6_reass_queues >= IP6_REASS_NQ ||
                    (q = kmem_zalloc(sizeof(*q), KM_NOSLEEP)) == NULL)
                        return NULL;
                memcpy(q->iq_addr, ip + 8, sizeof(q->iq_addr));
                memcpy(q->iq_id, frag + 4, sizeof(q->iq_id));
                q->iq_until = lbolt + IP6_REASS_LIFE;
                *link = q;
                ip6_reass_queues++;
        }
        if (q->iq_poisoned)
                return NULL;

        for (place = &q->iq_pieces; *place != NULL && (*place)->ip_off < off;
            place = &(*place)->ip_next)
                prev = *place;
        if ((prev != NULL && prev->ip_off + prev->ip_len > off) ||
            (*place != NULL && right > (*place)->ip_off) ||
            (q->iq_end != 0 && (right > q->iq_end ||
            (more && right == q->iq_end))) ||
            (!more && (q->iq_end != 0 || right <= q->iq_right)) ||
            (off == 0 && q->iq_right > UINT16_MAX - (hlen - IP6_BASELEN)) ||
            (q->iq_header != NULL &&
            right > UINT16_MAX - (q->iq_hlen - IP6_BASELEN))) {
                ip6_reass_clear(q);
                q->iq_poisoned = 1;   /* Discard later fragments of this ID. */
                return NULL;
        }
        if (q->iq_count >= IP6_REASS_NFRAG ||
            need > IP6_REASS_BYTES - ip6_reass_bytes ||
            (p = kmem_alloc(sizeof(*p) + len, KM_NOSLEEP)) == NULL)
                return NULL;
        if (off == 0) {
                q->iq_header = kmem_alloc(header_bytes, KM_NOSLEEP);
                if (q->iq_header == NULL) {
                        kmem_free(p, sizeof(*p) + len);
                        return NULL;
                }
                memcpy(q->iq_header, ip, header_bytes);
                q->iq_hlen = hlen;
                q->iq_previous = walk->iw_previous;
                q->iq_proto = frag[0];
                q->iq_upper = walk->iw_proto;
                q->iq_icmp = ip[walk->iw_upper];
        }
        p->ip_off = off;
        p->ip_len = len;
        memcpy(p->ip_data, frag + IP6_FRAGLEN, len);
        p->ip_next = *place;
        *place = p;
        ip6_reass_bytes += need;
        q->iq_count++;
        q->iq_have += len;
        if (right > q->iq_right)
                q->iq_right = right;
        if (!more)
                q->iq_end = right;
        if (q->iq_header == NULL || q->iq_end == 0 || q->iq_have != q->iq_end)
                return NULL;

        mp = ip6_reass_join(q);
        ip6_reass_remove(link);
        return mp;
}
