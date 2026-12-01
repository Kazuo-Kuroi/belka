/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

#ifndef _NETINET_IP6_PMTU_H_
#define _NETINET_IP6_PMTU_H_

#include <stddef.h>
#include <stdint.h>

#define IP6_MIN_MTU     1280
#define IP6_MTU_SLOTS   16
#define IP6_QUOTE_MIN   48      /* Base header and eight bytes after it. */
#define IP6_QUOTE_MAX   104

struct ip6_tx_record {
        uint64_t        tr_until;
        uint8_t         tr_hop[16];
        uint8_t         tr_quote[IP6_QUOTE_MAX];
        size_t          tr_len;
};

struct ip6_mtu_entry {
        uint64_t        me_until;
        uint8_t         me_src[16];
        uint8_t         me_dst[16];
        uint8_t         me_hop[16];
        uint32_t        me_mtu;
};

struct ip6_pmtu {
        struct ip6_tx_record pt_sent[IP6_MTU_SLOTS];
        struct ip6_mtu_entry pt_paths[IP6_MTU_SLOTS];
        unsigned int         pt_next;
};

void ip6_pmtu_record(struct ip6_pmtu *, const uint8_t *, const uint8_t *,
    size_t);
const struct ip6_tx_record *ip6_pmtu_match(const struct ip6_pmtu *,
    const uint8_t *, size_t);
unsigned int ip6_pmtu_get(const struct ip6_pmtu *, const uint8_t *,
    const uint8_t *, unsigned int);
void ip6_pmtu_reduce(struct ip6_pmtu *, const struct ip6_tx_record *,
    unsigned int);

#endif /* _NETINET_IP6_PMTU_H_ */
