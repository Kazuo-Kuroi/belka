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
int spf_status(struct spf_status *);
int spf_log_take(volatile uint64_t *, uint64_t);
int spf_replace2(const struct spf_config2 *);
void spf_status2(struct spf_status2 *);
/* Positive link IDs are attachments, zero is local, -1 excludes state. */
int spf_ip4(const mblk_t *, unsigned int, int, const char *);
int spf_ip4_forward(const mblk_t *, int, const char *, int, const char *, int);
int spf_ip6(const mblk_t *, unsigned int, int, const char *, size_t, size_t,
    uint8_t);
struct spf_flow;
int spf_flow_carry(const struct spf_config2 *, unsigned int,
    const struct spf_flow *, struct spf_flow *);

#endif /* _NETINET_SPF_VAR_H_ */
