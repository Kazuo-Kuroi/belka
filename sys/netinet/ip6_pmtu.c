/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/* Ethernet Path MTU estimates and the recent sends that can justify them. */

#include <sys/param.h>
#include <sys/systm.h>

#include <netinet/ip6_pmtu.h>

#define IP6_TX_LIFE     (60 * HZ)
#define IP6_MTU_LIFE    (600 * HZ)

void
ip6_pmtu_record(struct ip6_pmtu *pt, const uint8_t *hop, const uint8_t *ip,
    size_t len)
{
        struct ip6_tx_record *tr = &pt->pt_sent[pt->pt_next];

        if (len <= IP6_MIN_MTU)
                return;
        pt->pt_next = (pt->pt_next + 1) % IP6_MTU_SLOTS;
        memcpy(tr->tr_hop, hop, sizeof(tr->tr_hop));
        tr->tr_len = len;
        if (len > sizeof(tr->tr_quote))
                len = sizeof(tr->tr_quote);
        memcpy(tr->tr_quote, ip, len);
        tr->tr_until = lbolt + IP6_TX_LIFE;
}

/* Hop Limit can decrease in flight, and Traffic Class may be rewritten. */
static int
ip6_quote_equal(const uint8_t *sent, const uint8_t *quote, size_t len)
{
        return (sent[0] & 0xf0) == (quote[0] & 0xf0) &&
            (sent[1] & 0x0f) == (quote[1] & 0x0f) &&
            memcmp(sent + 2, quote + 2, 5) == 0 && quote[7] <= sent[7] &&
            memcmp(sent + 8, quote + 8, len - 8) == 0;
}

const struct ip6_tx_record *
ip6_pmtu_match(const struct ip6_pmtu *pt, const uint8_t *quote, size_t len)
{
        uint64_t now = lbolt;

        if (len < IP6_QUOTE_MIN)
                return NULL;
        for (unsigned int i = 0; i < IP6_MTU_SLOTS; i++) {
                unsigned int slot = (pt->pt_next + IP6_MTU_SLOTS - i - 1) %
                    IP6_MTU_SLOTS;
                const struct ip6_tx_record *tr = &pt->pt_sent[slot];
                size_t compare = len < IP6_QUOTE_MAX ? len : IP6_QUOTE_MAX;

                if (tr->tr_until > now && len <= tr->tr_len &&
                    ip6_quote_equal(tr->tr_quote, quote, compare))
                        return tr;
        }
        return NULL;
}

static int
ip6_mtu_equal(const struct ip6_mtu_entry *me, const uint8_t *hop,
    const uint8_t *ip)
{
        return memcmp(me->me_src, ip + 8, 16) == 0 &&
            memcmp(me->me_dst, ip + 24, 16) == 0 &&
            memcmp(me->me_hop, hop, 16) == 0;
}

unsigned int
ip6_pmtu_get(const struct ip6_pmtu *pt, const uint8_t *hop, const uint8_t *ip,
    unsigned int link_mtu)
{
        uint64_t now = lbolt;

        for (size_t i = 0; i < IP6_MTU_SLOTS; i++) {
                const struct ip6_mtu_entry *me = &pt->pt_paths[i];

                if (me->me_until > now && ip6_mtu_equal(me, hop, ip))
                        return me->me_mtu < link_mtu ? me->me_mtu : link_mtu;
        }
        return link_mtu;
}

void
ip6_pmtu_reduce(struct ip6_pmtu *pt, const struct ip6_tx_record *tr,
    unsigned int mtu)
{
        struct ip6_mtu_entry *slot = &pt->pt_paths[0];
        uint64_t now = lbolt;

        if (mtu < IP6_MIN_MTU || mtu >= tr->tr_len)
                return;
        for (size_t i = 0; i < IP6_MTU_SLOTS; i++) {
                struct ip6_mtu_entry *me = &pt->pt_paths[i];

                if (me->me_until > now &&
                    ip6_mtu_equal(me, tr->tr_hop, tr->tr_quote)) {
                        if (mtu >= me->me_mtu)
                                return;
                        slot = me;
                        break;
                }
                if (me->me_until < slot->me_until)
                        slot = me;
        }
        memcpy(slot->me_src, tr->tr_quote + 8, 16);
        memcpy(slot->me_dst, tr->tr_quote + 24, 16);
        memcpy(slot->me_hop, tr->tr_hop, 16);
        slot->me_mtu = mtu;
        slot->me_until = now + IP6_MTU_LIFE;
}
