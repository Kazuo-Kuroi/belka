/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-25
 * SPDX-License-Identifier: MIT
 */

/*
 * What IPv4 and IPv6 share for the transmit offloads an Ethernet
 * driver may have (see doc/design/decisions.md, "virtio-net
 * offloads"): finishing a checksum left partial, and cutting a large
 * TCP segment into ones the link takes, when the driver cannot.
 */

#ifndef _NETINET_IN_OFFLOAD_H_
#define _NETINET_IN_OFFLOAD_H_

#include <stddef.h>
#include <stdint.h>

#include <sys/stream.h>

/* A pseudo-header sum folded, as a partial checksum field holds it. */
uint16_t in_partial(uint32_t);

/*
 * Finish mp's TCP or UDP checksum (proto) at byte off, left partial
 * (MSGO_CKPART). 0, or -1 if the header cannot be reached.
 */
int     in_cksum_finish(mblk_t *, size_t, uint8_t);

/*
 * Cut a TCP datagram marked MSGO_TSO into datagrams of b_mss data bytes
 * each, chained by b_next; v6 for an IPv6 one (base header only).
 * Their checksums are left partial if partial, else finished. Consumes
 * mp; NULL if it cannot (the datagram is dropped).
 */
mblk_t  *in_segment(mblk_t *, size_t, int, int);

#endif /* _NETINET_IN_OFFLOAD_H_ */
