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

struct ip6_ifattach {
        int32_t         ia_muxid;
        uint8_t         ia_addr[16];
};

#endif /* _NETINET_IP6_VAR_H_ */
