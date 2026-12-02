/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

#ifndef _NETINET_IP6_EXT_H_
#define _NETINET_IP6_EXT_H_

#include <stddef.h>
#include <stdint.h>

#include <sys/stream.h>

#define IP6_BASELEN     40
#define IP6_TCP_HLEN    20
#define IP6_FRAGLEN     8
#define IP6_NH_FRAG     44
#define IP6_NH_ICMP     58
#define IP6_ERROR_QUOTE (1280 - IP6_BASELEN - 8)

enum ip6_walk_result { IP6_WALK_DROP, IP6_WALK_UPPER, IP6_WALK_FRAGMENT };

struct ip6_walk {
        size_t          iw_upper;
        size_t          iw_fragment;
        size_t          iw_previous;
        uint8_t         iw_proto;
        uint8_t         iw_error;       /* ICMPv6 Parameter Problem required. */
        uint8_t         iw_code;
        uint8_t         iw_multicast;   /* Option action 10 is an exception. */
        uint32_t        iw_pointer;
};

struct ip6_frag_queue;
struct ip6_reassembly {
        struct ip6_frag_queue *ir_head;
};

enum ip6_walk_result ip6_walk_headers(const uint8_t *, size_t,
    struct ip6_walk *);
mblk_t *ip6_reass_input(struct ip6_reassembly *, const uint8_t *, size_t,
    const struct ip6_walk *);
typedef void (*ip6_reass_timeout_fn)(void *, const uint8_t *, size_t);
int ip6_reass_expire(struct ip6_reassembly *, ip6_reass_timeout_fn, void *);
void ip6_reass_flush(struct ip6_reassembly *);

#endif /* _NETINET_IP6_EXT_H_ */
