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
#endif /* _NETINET_SPF_RULES_H_ */
