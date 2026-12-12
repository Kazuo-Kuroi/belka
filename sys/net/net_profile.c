/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-12
 * SPDX-License-Identifier: MIT
 */

#include <net/net_profile.h>

#ifdef BELKA_NET_PROFILE
#include <sys/systm.h>

int net_profile_enabled;
volatile uint64_t net_profile_counts[NP_COUNTERS];

static struct {
        volatile uint64_t calls;
        volatile uint64_t samples;
        volatile uint64_t ns;
} timers[NP_TIMERS];

#define NP_NAME(name) #name,
static const char *const counter_names[] = { NET_PROFILE_COUNTERS(NP_NAME) };
static const char *const timer_names[] = { NET_PROFILE_TIMERS(NP_NAME) };
#undef NP_NAME

uint64_t
net_profile_start(enum net_profile_timer timer)
{
        /* Stagger samples across timers that run on the same packet. */
        uint64_t call = atomic_inc_64_nv(&timers[timer].calls);

        return ((call + (unsigned int)timer * 11) % 64 == 0) ? gethrtime() : 0;
}

void
net_profile_end(enum net_profile_timer timer, uint64_t start)
{
        uint64_t elapsed = gethrtime() - start;

        atomic_add_64(&timers[timer].ns, elapsed);
        atomic_inc_64_nv(&timers[timer].samples);
}

/* The shutdown path has stopped the other CPUs. */
void
net_profile_dump(void)
{
        if (!net_profile_enabled)
                return;
        for (int i = 0; i < NP_COUNTERS; i++)
                printf("netprofile count %s %ju\n", counter_names[i],
                    (uintmax_t)atomic_load_64(&net_profile_counts[i]));
        for (int i = 0; i < NP_TIMERS; i++)
                printf("netprofile time %s %ju %ju %ju\n", timer_names[i],
                    (uintmax_t)atomic_load_64(&timers[i].calls),
                    (uintmax_t)atomic_load_64(&timers[i].samples),
                    (uintmax_t)atomic_load_64(&timers[i].ns));
}
#endif
