/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

#ifndef _NETINET_SPF_RULES_H_
#define _NETINET_SPF_RULES_H_

#include <netinet/in.h>

/* Shared by the kernel and spfctl after including <sys/spf.h>. */
static inline int
spf_rule_valid(const struct spf_rule *r)
{
        unsigned int maxbits;

        switch (r->sr_family) {
        case 0: maxbits = 0; break;
        case 4: maxbits = 32; break;
        case 6: maxbits = 128; break;
        default: return 0;
        }
        if (r->sr_srcbits > maxbits || r->sr_dstbits > maxbits ||
            r->sr_direction > SPF_OUT || r->sr_link > SPF_EXTERNAL ||
            (r->sr_action != SPF_PASS && r->sr_action != SPF_BLOCK) ||
            r->sr_proto > SPF_ANY_PROTO || (r->sr_flags & ~SPF_FLAGS) != 0 ||
            r->sr_pad[0] != 0 || r->sr_pad[1] != 0)
                return 0;
        if ((r->sr_flags & SPF_FRAGMENT) != 0 &&
            (r->sr_flags & (SPF_SPORT | SPF_DPORT | SPF_ICMP_TYPE)) != 0)
                return 0;
        if ((r->sr_flags & (SPF_SPORT | SPF_DPORT)) != 0 &&
            r->sr_proto != IPPROTO_TCP && r->sr_proto != IPPROTO_UDP)
                return 0;
        if ((r->sr_flags & SPF_KEEP_STATE) != 0 &&
            (r->sr_action != SPF_PASS ||
            (r->sr_proto != IPPROTO_TCP && r->sr_proto != IPPROTO_UDP) ||
            (r->sr_flags & SPF_FRAGMENT) != 0))
                return 0;
        if ((r->sr_flags & SPF_ICMP_TYPE) != 0 &&
            !((r->sr_family == 4 && r->sr_proto == IPPROTO_ICMP) ||
              (r->sr_family == 6 && r->sr_proto == 58))) /* ICMPv6 */
                return 0;
        return 1;
}

/* Names are matched byte for byte and can be used safely in syslog. */
static inline int
spf_ifname_valid(const char *name)
{
        for (unsigned int i = 0; i < SPF_IFNAMELEN; i++) {
                unsigned char c = name[i];

                if (c == '\0')
                        return 1;
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-'))
                        return 0;
        }
        return 0;
}

static inline int
spf_rule2_valid(const struct spf_rule2 *r, const struct spf_term *pool,
    unsigned int terms)
{
        struct spf_rule base = r->sr_base;

        base.sr_flags &= ~SPF_LOG;
        if (!spf_rule_valid(&base) || !spf_ifname_valid(r->sr_ifname) ||
            (r->sr_ifname[0] != '\0' && base.sr_link != 0))
                return 0;
        for (unsigned int i = 0; i < SPF_NOPERANDS; i++) {
                const struct spf_set *set = &r->sr_set[i];
                int port = i >= SPF_SRC_PORT;

                if (set->ss_first > terms || set->ss_count > terms - set->ss_first ||
                    set->ss_count > SPF2_MAX_SET ||
                    set->ss_negate > 1 || (set->ss_count == 0 && set->ss_negate) ||
                    set->ss_pad[0] || set->ss_pad[1] || set->ss_pad[2] ||
                    (set->ss_count && port &&
                    !(base.sr_flags & (i == SPF_SRC_PORT ? SPF_SPORT : SPF_DPORT))))
                        return 0;
                for (unsigned int j = 0; j < set->ss_count; j++) {
                        const struct spf_term *t = &pool[set->ss_first + j];

                        if (t->st_pad[0] || t->st_pad[1] || t->st_pad[2] ||
                            (port ? t->st_low > t->st_high :
                            t->st_bits > (base.sr_family == 6 ? 128 :
                            base.sr_family == 4 ? 32 : 0)))
                                return 0;
                }
        }
        return 1;
}
#endif /* _NETINET_SPF_RULES_H_ */
