/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

#ifndef _NETINET_SPF_VAR_H_
#define _NETINET_SPF_VAR_H_

#include <stddef.h>
#include <stdint.h>

#include <sys/spf.h>
#include <sys/stream.h>

int spf_replace(const struct spf_config *);
void spf_status(struct spf_status *);
/* Positive link IDs are attachments, zero is local, -1 excludes state. */
int spf_ip4(const mblk_t *, unsigned int, int);
int spf_ip4_forward(const mblk_t *, int, int, int);
int spf_ip6(const mblk_t *, unsigned int, int, size_t, size_t,
    uint8_t);
struct spf_flow;
int spf_flow_carry(const struct spf_config *, unsigned int,
    const struct spf_flow *, struct spf_flow *);

#endif /* _NETINET_SPF_VAR_H_ */
