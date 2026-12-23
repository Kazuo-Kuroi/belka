/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * The load average: every five seconds, the number of LWPs running or
 * runnable (kthread_nrunnable) is folded into three exponentially
 * decaying averages, over one, five and fifteen minutes, as Unix has
 * always kept them. They are fixed point, FSCALE to one, since the
 * kernel does no floating point; getloadavg (Belka's 284) copies them
 * out, and libc's getloadavg divides.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/errno.h>
#include <sys/kthread.h>
#include <sys/loadavg.h>
#include <sys/param.h>
#include <sys/spinlock.h>
#include <sys/sysent.h>
#include <sys/systm.h>

#define LOADAV_PERIOD   5               /* seconds between samples */

/*
 * exp(-5 / 60), exp(-5 / 300) and exp(-5 / 900), times FSCALE: how much
 * of each average a sample keeps.
 */
static const uint64_t loadav_decay[LOADAVG_NSTATS] = {
        1884,   /* 0.9200 */
        2014,   /* 0.9835 */
        2037,   /* 0.9945 */
};

static struct spinlock loadav_lock = SPINLOCK_INITIALIZER("loadavg");
static uint64_t loadav[LOADAVG_NSTATS];

static void
loadav_sample(void *arg __unused)
{
        uint64_t n = (uint64_t)kthread_nrunnable() * FSCALE;
        int s = spin_lock(&loadav_lock);

        for (int i = 0; i < LOADAVG_NSTATS; i++)
                loadav[i] = (loadav[i] * loadav_decay[i] +
                    n * (FSCALE - loadav_decay[i])) >> FSHIFT;
        spin_unlock(&loadav_lock, s);
        (void)timeout(loadav_sample, NULL, LOADAV_PERIOD * HZ);
}

void
loadavg_init(void)
{
        (void)timeout(loadav_sample, NULL, LOADAV_PERIOD * HZ);
}

/*
 * getloadavg(uint32_t loads[], n): up to LOADAVG_NSTATS averages, FSCALE
 * to one; returns how many.
 */
int
sys_getloadavg(const uint64_t *args, uint64_t *rv)
{
        uint32_t out[LOADAVG_NSTATS];
        unsigned int n = (unsigned int)args[1];
        int s, error;

        if (n > LOADAVG_NSTATS)
                n = LOADAVG_NSTATS;
        s = spin_lock(&loadav_lock);
        for (unsigned int i = 0; i < n; i++)
                out[i] = (uint32_t)loadav[i];
        spin_unlock(&loadav_lock, s);
        if (n > 0 && (error = copyout(out, (void *)(uintptr_t)args[0],
            n * sizeof(out[0]))) != 0)
                return error;
        rv[0] = n;
        return 0;
}
