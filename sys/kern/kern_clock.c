/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-07
 * SPDX-License-Identifier: MIT
 */

/*
 * The clock tick.
 *
 * clock() runs HZ times a second on the bootstrap processor, from the
 * timer interrupt. lbolt counts ticks since the clock started, as in
 * System V. Callouts, time of day, and scheduler accounting are added
 * here as they arrive; per-processor work happens in the machine-
 * dependent tick handler on every processor.
 *
 * adjtime() slews the time of day: clock() moves boottime_ns by at
 * most ADJ_RATE a tick towards the correction asked for, 500 parts
 * per million, until it is all made. The high-resolution clock is not
 * slewed.
 *
 * gethrtime() is the high-resolution clock: nanoseconds since the clock
 * started, from the machine's nanosecond clock where it has one (the
 * invariant TSC on amd64), else from lbolt. Processors' clocks can
 * differ a little, so the latest value read on any processor is kept,
 * and no reader gets an earlier one.
 */

#include <stdint.h>

#include <sys/errno.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/spinlock.h>
#include <sys/systm.h>
#include <sys/time.h>

#include <machine/atomic.h>
#include <machine/md_var.h>

volatile uint64_t lbolt;
int64_t boottime_ns;
static volatile uint64_t hrtime_last;

/* 500 ppm of a tick: 5 microseconds at HZ 100. */
#define ADJ_RATE        ((int64_t)(NANOSEC / HZ / 2000))

static struct spinlock adj_lock = SPINLOCK_INITIALIZER("adjtime");
static int64_t adj_left;                /* ns still to slew, under adj_lock */

uint64_t
gethrtime(void)
{
        uint64_t t, last, prev;

        t = md_hrtime_ok ? md_hrtime() : lbolt * (NANOSEC / HZ);
        last = hrtime_last;
        while (t > last) {
                if ((prev = atomic_cas_64(&hrtime_last, last, t)) == last)
                        return t;
                last = prev;
        }
        return last;
}

void
gethrestime(struct timespec *ts)
{
        int64_t ns = __atomic_load_n(&boottime_ns, __ATOMIC_RELAXED) +
            (int64_t)gethrtime();
        int64_t sec = ns / (int64_t)NANOSEC;

        if (ns % (int64_t)NANOSEC < 0)
                sec--;
        ts->tv_sec = sec;
        ts->tv_nsec = (long)(ns - sec * (int64_t)NANOSEC);
}

/*
 * Slew the time of day by delta ns from now on, in place of what was
 * left of an earlier correction, which *oldp is given if oldp is not
 * NULL. A delta of 0 with set 0 only asks.
 */
void
clock_adjust(int set, int64_t delta, int64_t *oldp)
{
        int s = spin_lock(&adj_lock);

        if (oldp != NULL)
                *oldp = adj_left;
        if (set)
                adj_left = delta;
        spin_unlock(&adj_lock, s);
}

/* One tick of slewing. */
static void
clock_slew(void)
{
        int64_t step;
        int s;

        if (__atomic_load_n(&adj_left, __ATOMIC_RELAXED) == 0)
                return;
        s = spin_lock(&adj_lock);
        step = adj_left > ADJ_RATE ? ADJ_RATE : adj_left < -ADJ_RATE ?
            -ADJ_RATE : adj_left;
        adj_left -= step;
        __atomic_add_fetch(&boottime_ns, step, __ATOMIC_RELAXED);
        spin_unlock(&adj_lock, s);
}

void
clock(void)
{
        lbolt++;
        clock_slew();
        callout_tick();
}
