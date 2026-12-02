/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-22
 * SPDX-License-Identifier: MIT
 */

/*
 * Internet addresses and protocol numbers, for the kernel. Addresses
 * are kept in network byte order, as on the wire; htonl and the rest
 * convert, in plain C.
 */

#ifndef _NETINET_IN_H_
#define _NETINET_IN_H_

#include <stdint.h>

#include <machine/endian.h>

typedef uint32_t        in_addr_t;
typedef uint16_t        in_port_t;

struct in_addr {
        in_addr_t       s_addr;
};

/* An IPv4 socket address; the port and address in network order. */
struct sockaddr_in {
        uint16_t        sin_family;     /* AF_INET */
        in_port_t       sin_port;
        struct in_addr  sin_addr;
        uint8_t         sin_zero[8];
};

struct in6_addr {
        union {
                uint8_t  ia_bytes[16];
                uint32_t ia_words[4];
        } ia_union;
};
#define s6_addr ia_union.ia_bytes

struct sockaddr_in6 {
        uint16_t        sin6_family;
        in_port_t       sin6_port;
        uint32_t        sin6_flowinfo;
        struct in6_addr sin6_addr;
        uint32_t        sin6_scope_id;
};

#ifdef _KERNEL
union inet_sockaddr {
        struct sockaddr_in  sin;
        struct sockaddr_in6 sin6;
};

static inline int
in6_unspecified(const struct in6_addr *addr)
{
        return (addr->ia_union.ia_words[0] | addr->ia_union.ia_words[1] |
            addr->ia_union.ia_words[2] | addr->ia_union.ia_words[3]) == 0;
}

static inline int
in6_linklocal(const struct in6_addr *addr)
{
        return addr->s6_addr[0] == 0xfe && (addr->s6_addr[1] & 0xc0) == 0x80;
}

static inline int
in6_v4mapped(const struct in6_addr *addr)
{
        return (addr->ia_union.ia_words[0] | addr->ia_union.ia_words[1]) == 0 &&
            addr->s6_addr[8] == 0 && addr->s6_addr[9] == 0 &&
            addr->s6_addr[10] == 0xff && addr->s6_addr[11] == 0xff;
}
#endif

#define IPPROTO_IP      0
#define IPPROTO_ICMP    1
#define IPPROTO_TCP     6
#define IPPROTO_UDP     17
#define IPPROTO_IPV6    41
#define IPV6_V6ONLY     26
#define IPPROTO_RAW     255

/* Options, at level IPPROTO_IP (numbered as Linux numbers them). */
#define IP_TOS          1
#define IP_TTL          2
#define IP_HDRINCL      3       /* raw sockets: the caller writes the header */

static inline uint16_t
in_bswap16(uint16_t x)
{
        return (uint16_t)((x << 8) | (x >> 8));
}

static inline uint32_t
in_bswap32(uint32_t x)
{
        return (x << 24) | ((x & 0xff00) << 8) | ((x >> 8) & 0xff00) |
            (x >> 24);
}

#if _BYTE_ORDER == _LITTLE_ENDIAN
#define htons(x)        in_bswap16((uint16_t)(x))
#define ntohs(x)        in_bswap16((uint16_t)(x))
#define htonl(x)        in_bswap32((uint32_t)(x))
#define ntohl(x)        in_bswap32((uint32_t)(x))
#else
#define htons(x)        ((uint16_t)(x))
#define ntohs(x)        ((uint16_t)(x))
#define htonl(x)        ((uint32_t)(x))
#define ntohl(x)        ((uint32_t)(x))
#endif

#define INADDR_ANY              ((in_addr_t)0)
#define INADDR_BROADCAST        ((in_addr_t)0xffffffff)
#define INADDR_LOOPBACK         ((in_addr_t)0x7f000001)  /* host order */

#endif /* _NETINET_IN_H_ */
