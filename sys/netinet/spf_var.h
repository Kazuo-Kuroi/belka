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
int spf_ip4(const mblk_t *, unsigned int, unsigned int);
int spf_ip6(const mblk_t *, unsigned int, unsigned int, size_t, size_t,
    uint8_t);

#endif /* _NETINET_SPF_VAR_H_ */
