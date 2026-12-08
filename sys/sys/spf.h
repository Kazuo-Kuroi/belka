/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

#ifndef _SYS_SPF_H_
#define _SYS_SPF_H_

#include <stdint.h>

/* Privileged I_STR requests on /dev/ip, applying to both IP families. */
#define SPF_REPLACE     (('F' << 8) | 1)
#define SPF_STATUS      (('F' << 8) | 2)
#define SPF_VERSION     1
#define SPF_MAX_RULES   128

#define SPF_DISABLED    0
#define SPF_PASS        1
#define SPF_BLOCK       2
#define SPF_IN          1
#define SPF_OUT         2
#define SPF_LOOPBACK    1
#define SPF_EXTERNAL    2
#define SPF_QUICK       0x01
#define SPF_FRAGMENT    0x02
#define SPF_SPORT       0x04
#define SPF_DPORT       0x08
#define SPF_ICMP_TYPE   0x10
#define SPF_KEEP_STATE  0x20
#define SPF_FLAGS       0x3f
#define SPF_ANY_PROTO   256

struct spf_rule {
        uint8_t         sr_src[16];     /* Addresses are in network order. */
        uint8_t         sr_dst[16];
        uint16_t        sr_sport;       /* Other scalars are in host order. */
        uint16_t        sr_dport;
        uint16_t        sr_proto;
        uint8_t         sr_srcbits;
        uint8_t         sr_dstbits;
        uint8_t         sr_family;      /* 0, 4, or 6 */
        uint8_t         sr_direction;   /* 0, SPF_IN, or SPF_OUT */
        uint8_t         sr_link;        /* 0, SPF_LOOPBACK, or SPF_EXTERNAL */
        uint8_t         sr_action;
        uint8_t         sr_flags;
        uint8_t         sr_icmp_type;
        uint8_t         sr_pad[2];
};

struct spf_config {
        uint32_t        sc_version;
        uint16_t        sc_count;
        uint8_t         sc_default;
        uint8_t         sc_pad;
        struct spf_rule sc_rules[SPF_MAX_RULES];
};

struct spf_status {
        uint32_t        ss_version;
        uint16_t        ss_count;
        uint8_t         ss_default;
        uint8_t         ss_pad;
        uint64_t        ss_fallback;    /* Evaluations decided by the fallback. */
        uint64_t        ss_matches[SPF_MAX_RULES]; /* Final verdicts by rule. */
};

#define SPF_REPLACE2    (('F' << 8) | 3)
#define SPF_STATUS2     (('F' << 8) | 4)
#define SPF_VERSION2    2
#define SPF2_MAX_RULES  1024
#define SPF2_MAX_TERMS  4096
#define SPF2_MAX_SET    32
#define SPF_IFNAMELEN   16
#define SPF_LOG         0x40
#define SPF2_STATE_MIN  512
#define SPF2_STATE_MAX  16384
#define SPF2_STATE_DEFAULT 4096

enum spf_operand { SPF_SRC_ADDR, SPF_DST_ADDR, SPF_SRC_PORT, SPF_DST_PORT,
        SPF_NOPERANDS };

struct spf_set {
        uint16_t        ss_first;
        uint16_t        ss_count;
        uint8_t         ss_negate;
        uint8_t         ss_pad[3];
};

struct spf_term {
        uint8_t         st_addr[16];
        uint16_t        st_low;         /* Inclusive port interval. */
        uint16_t        st_high;
        uint8_t         st_bits;        /* Address prefix. */
        uint8_t         st_pad[3];
};

struct spf_rule2 {
        struct spf_rule sr_base;
        char            sr_ifname[SPF_IFNAMELEN];
        struct spf_set  sr_set[SPF_NOPERANDS];
};

struct spf_config2 {
        uint32_t        sc_version;
        uint32_t        sc_states;      /* Per family, power of two. */
        uint16_t        sc_count;
        uint16_t        sc_terms;
        uint8_t         sc_default;
        uint8_t         sc_syn_evict;
        uint8_t         sc_pad[2];
        struct spf_rule2 sc_rules[SPF2_MAX_RULES];
        struct spf_term sc_pool[SPF2_MAX_TERMS];
};

struct spf_status2 {
        uint32_t        ss_version;
        uint32_t        ss_states;
        uint16_t        ss_count;
        uint8_t         ss_default;
        uint8_t         ss_syn_evict;
        uint32_t        ss_pad;
        uint64_t        ss_fallback;
        uint64_t        ss_matches[SPF2_MAX_RULES];
};
#endif /* _SYS_SPF_H_ */
