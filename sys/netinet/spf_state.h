/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

#ifndef _NETINET_SPF_STATE_H_
#define _NETINET_SPF_STATE_H_

#include <stdint.h>

#include <sys/siphash.h>
#include <sys/spf.h>
#include <sys/stream.h>

#define SPF_FLOW_WAYS           4

struct spf_endpoint {
        uint8_t         se_addr[16];
        int32_t         se_link;        /* Attachment ID, or 0 for local. */
        uint16_t        se_port;
        uint16_t        se_pad;
};

struct spf_key {
        struct spf_endpoint sk_end[2];
        uint8_t         sk_proto;
};

struct spf_segment {
        uint32_t        sg_seq;
        uint32_t        sg_ack;
        uint32_t        sg_data;
        uint16_t        sg_window;
        uint8_t         sg_flags;
        uint8_t         sg_scale;       /* 0xff when no scale was offered. */
};

struct spf_peer {
        uint32_t        sp_isn;
        uint32_t        sp_sent;       /* Highest observed end of a segment. */
        uint32_t        sp_ack;        /* Highest ACK received from the peer. */
        uint32_t        sp_edge;       /* Furthest announced receive edge. */
        uint32_t        sp_maxwin;     /* Bounds late retransmissions. */
        uint32_t        sp_fin;
        uint8_t         sp_scale;
        uint8_t         sp_closed;     /* FIN sent by this peer. */
};

struct spf_flow {
        struct spf_key  sf_key;
        uint64_t        sf_until;
        struct spf_peer sf_peer[2];
        uint8_t         sf_phase;
        uint16_t        sf_rule[2];    /* One-based ingress and egress rules. */
        char            sf_ifname[2][SPF_IFNAMELEN];
};

struct spf_flows {
        struct spf_flow (*st_bucket)[SPF_FLOW_WAYS];
        unsigned int    st_sets;
        int             st_evict;
};

int spf_flow_half_open(const struct spf_flow *);
struct spf_flow *spf_flow_find(struct spf_flows *, const uint8_t *,
    const struct spf_key *, uint64_t, struct spf_flow **, int *);
int spf_read_bytes(const mblk_t *, size_t, void *, size_t);
int spf_segment_read(const mblk_t *, size_t, size_t, unsigned int, uint8_t,
    const struct spf_flow *, struct spf_segment *);
int spf_flow_start(struct spf_flow *, const struct spf_key *,
    const struct spf_segment *, uint64_t);
int spf_flow_step(struct spf_flow *, const struct spf_segment *, int, uint64_t);

#endif /* _NETINET_SPF_STATE_H_ */
