/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-12
 * SPDX-License-Identifier: MIT
 */

#ifndef _NET_NET_PROFILE_H_
#define _NET_NET_PROFILE_H_

#ifdef BELKA_NET_PROFILE
#include <stdint.h>
#include <sys/time.h>
#include <machine/atomic.h>

#define NET_PROFILE_COUNTERS(X) \
        X(rx_kicks) X(tx_kicks) X(rx_irqs) X(tx_irqs) \
        X(rx_completions) X(tx_completions) X(rx_worker_batches) \
        X(tx_buffer_allocs) X(tx_copy_bytes) X(tx_ring_full) X(tx_errors) \
        X(dl_rx_allocs) X(dl_rx_copy_bytes) X(dl_rx_drops) \
        X(dl_tx_allocs) X(dl_tx_copy_bytes) X(dl_tx_drops) \
        X(syncq_puts) X(syncq_busy) \
        X(tcp_rx_data) X(tcp_rx_ack_only) X(tcp_tx_data) X(tcp_tx_ack_only) \
        X(tcp_tx_allocs) X(tcp_tx_copy_bytes) X(tcp_tx_resource_drops) \
        X(tcp_retransmit_data) X(tcp_rto) X(tcp_peer_window_blocks) \
        X(tcp_cwnd_blocks) X(tcp_nagle_blocks) \
        X(tcp_peer_window_wait_ns) X(tcp_cwnd_wait_ns) \
        X(tx_direct_frames) X(tx_direct_bytes)

#define NET_PROFILE_TIMERS(X) \
        X(rx_dispatch) X(rx_refill) X(tx_submit) X(syncq_wait) \
        X(ip_input) X(ip_output) X(tcp_input) X(tcp_output)

#define NP_ENUM(name) NP_##name,
enum net_profile_counter { NET_PROFILE_COUNTERS(NP_ENUM) NP_COUNTERS };
enum net_profile_timer { NET_PROFILE_TIMERS(NP_ENUM) NP_TIMERS };
#undef NP_ENUM

extern int net_profile_enabled;
extern volatile uint64_t net_profile_counts[NP_COUNTERS];

void net_profile_dump(void);
uint64_t net_profile_start(enum net_profile_timer);
void net_profile_end(enum net_profile_timer, uint64_t);

#define NP_ADD(name, value) do { \
        if (net_profile_enabled) \
                atomic_add_64(&net_profile_counts[NP_##name], (value)); \
} while (0)
#define NP_START(name) (net_profile_enabled ? net_profile_start(NP_##name) : 0)
#define NP_END(name, start) do { \
        if ((start) != 0) \
                net_profile_end(NP_##name, (start)); \
} while (0)
#else
#define NP_ADD(name, value) ((void)0)
#define NP_START(name) 0
#define NP_END(name, start) ((void)(start))
#endif

#define NP_INC(name) NP_ADD(name, 1)

#endif /* _NET_NET_PROFILE_H_ */
