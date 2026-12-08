/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

#ifndef _NETINET_IP6_VAR_H_
#define _NETINET_IP6_VAR_H_

#include <stdint.h>

/* Bring-up interface shared with the wire test, pending address management. */
#define IP6_IFATTACH    (('I' << 8) | 12)
#define IP6_ROUTEADD    (('I' << 8) | 13)
#define IP6_ROUTEDEL    (('I' << 8) | 14)
#define IP6_BINDPROTO   (('I' << 8) | 15)       /* int32_t, ICMPv6, UDP or TCP. */
#define IP6_IFAUTO      (('I' << 8) | 16)       /* int32_t muxid, link-local. */

#define IP6_IFNAME      (('I' << 8) | 17)
#define IP6_NAMELEN     16

struct ip6_ifname {
        int32_t         in_muxid;
        char            in_name[IP6_NAMELEN];
};

struct ip6_ifattach {
        int32_t         ia_muxid;
        uint8_t         ia_addr[16];
        uint32_t        ia_prefixlen;   /* Omitted by the original /64 ioctl. */
};

struct ip6_route {
        int32_t         ir_muxid;       /* Output link and gateway scope. */
        uint32_t        ir_prefixlen;
        uint8_t         ir_prefix[16];  /* Network byte order, host bits zero. */
        uint8_t         ir_gateway[16]; /* :: for a directly attached route. */
};

/*
 * UDP and TCP exchange IPv6 packets in b_cont. A positive id_error
 * accompanies the quoted packet of an incoming ICMPv6 error. A negative
 * IP6_PORT_UNREACH asks IP to answer the invoking datagram.
 */
#define IP6_PORT_UNREACH (-1)
struct ip6_datagram {
        uint32_t        id_scope;       /* IPv6 link's muxid, or zero. */
        uint32_t        id_offset;
        int32_t         id_error;
        uint32_t        id_local;       /* IP delivered it without Ethernet. */
};

#endif /* _NETINET_IP6_VAR_H_ */
