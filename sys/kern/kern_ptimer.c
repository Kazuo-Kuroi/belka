/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * POSIX timers: timer_create, timer_settime, timer_gettime,
 * timer_getoverrun and timer_delete (Belka's calls 276-280), and
 * Belka's timer_wait (281), on which libc builds SIGEV_THREAD.
 *
 * Each process may have TIMER_MAX timers, on CLOCK_REALTIME or
 * CLOCK_MONOTONIC, kept in clock ticks as the interval timers are
 * (kern_itimer.c): a timer is a callout, reloaded with its interval
 * when it expires. A time of day asked for absolutely (TIMER_ABSTIME)
 * is measured once, when the timer is set; setting the clock later
 * does not move it.
 *
 * When one expires it notifies as it was made to:
 *
 *   TN_NONE     not at all; timer_gettime shows it
 *   TN_SIGNAL   its signal, to the process, with si_code SI_TIMER, its
 *               id and its value. While that is pending, further
 *               expirations are counted instead (the overrun), and the
 *               count goes with the signal when an LWP takes it
 *               (ptimer_taken, from sig_take); timer_getoverrun gives
 *               the count the last signal taken had.
 *   TN_WAIT     a waiter in timer_wait is woken, with the expirations
 *               since the last; libc's thread for SIGEV_THREAD waits.
 *
 * The timers go at exec and at exit, and are not inherited by fork.
 *
 * Locking: a timer's state is under p_siglock, which the callout and
 * sig_take hold too. Deleting or re-setting a timer clears pt_callout
 * first, so a callout already on its way does nothing, and untimeout()
 * then waits for it; a timer is armed again only after that. p_timers,
 * once made, lasts as long as the process; it is made under p_lock.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/ptimer.h>
#include <sys/signal.h>
#include <sys/spinlock.h>
#include <sys/synch.h>
#include <sys/sysent.h>
#include <sys/systm.h>
#include <sys/time.h>

#define NSEC            1000000000LL

struct ptimer {
        struct proc     *pt_proc;
        int             pt_inuse;
        int             pt_clock;       /* CLOCK_REALTIME, CLOCK_MONOTONIC */
        int             pt_notify;      /* TN_* */
        int             pt_signo;
        union sigval    pt_value;
        toid_t          pt_callout;     /* 0 if disarmed */
        uint64_t        pt_when;        /* the lbolt it expires at */
        uint64_t        pt_ival;        /* its interval in ticks, or 0 */
        int             pt_pending;     /* its signal posted, not taken */
        int             pt_overrun;     /* expirations since, if so */
        int             pt_lastoverrun; /* the last signal taken's count */
        uint64_t        pt_fired;       /* TN_WAIT: expirations unseen */
        uint64_t        pt_gen;         /* bumped at every delete */
        struct sv       pt_sv;          /* timer_wait sleeps here */
};

struct ptimers {
        struct ptimer   pts_timer[TIMER_MAX];
};

/* A time from user mode, sec and nsec, in ticks rounded up. */
static int
ts_to_ticks(const int64_t ts[2], uint64_t *ticks)
{
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= NSEC ||
            ts[0] > (int64_t)(UINT32_MAX / HZ))
                return EINVAL;
        *ticks = (uint64_t)ts[0] * HZ +
            ((uint64_t)ts[1] * HZ + NSEC - 1) / NSEC;
        return 0;
}

static void
ticks_to_ts(uint64_t ticks, int64_t ts[2])
{
        ts[0] = (int64_t)(ticks / HZ);
        ts[1] = (int64_t)(ticks % HZ) * (NSEC / HZ);
}

/* The clock's time now, in nanoseconds. */
static int64_t
clock_now(int clock)
{
        struct timespec ts;

        if (clock == CLOCK_MONOTONIC)
                return (int64_t)gethrtime();
        gethrestime(&ts);
        return ts.tv_sec * NSEC + ts.tv_nsec;
}

/*
 * A timer's id: its slot, and above that its generation, so that the
 * id of a deleted timer does not name the next in its slot.
 */
static int32_t
ptimer_id(const struct ptimer *pt)
{
        const struct ptimers *pts = pt->pt_proc->p_timers;

        return (int32_t)((pt->pt_gen % PTIMER_GENS) * TIMER_MAX +
            (uint64_t)(pt - pts->pts_timer));
}

/*
 * The caller's timer with this id, or NULL. p_siglock need not be
 * held: the array lasts, and what matters is checked again under it.
 */
static struct ptimer *
ptimer_find(struct proc *p, int64_t id)
{
        struct ptimers *pts = __atomic_load_n(&p->p_timers, __ATOMIC_ACQUIRE);
        struct ptimer *pt;

        if (pts == NULL || id < 0 || id > INT32_MAX)
                return NULL;
        pt = &pts->pts_timer[id % TIMER_MAX];
        if (!pt->pt_inuse || ptimer_id(pt) != id)
                return NULL;
        return pt;
}

/* --- Expiry --- */

/*
 * Notify for pt. p_siglock is held. A signal still pending from an
 * earlier expiry is not posted again; the expiry counts as an overrun.
 */
static void
ptimer_notify(struct ptimer *pt)
{
        struct proc *p = pt->pt_proc;
        siginfo_t si;

        switch (pt->pt_notify) {
        case TN_SIGNAL:
                if (pt->pt_pending &&
                    (p->p_sigpend & sigbit(pt->pt_signo)) != 0) {
                        if (pt->pt_overrun < TIMER_OVERRUN_MAX)
                                pt->pt_overrun++;
                        break;
                }
                memset(&si, 0, sizeof(si));
                si.si_signo = pt->pt_signo;
                si.si_code = SI_TIMER;
                si.si_timerid = ptimer_id(pt);
                si.si_value = pt->pt_value;
                pt->pt_overrun = 0;
                pt->pt_pending = 1;
                (void)sigtoproc_locked(p, pt->pt_signo, &si);
                break;
        case TN_WAIT:
                pt->pt_fired++;
                sv_broadcast(&pt->pt_sv);
                break;
        }
}

static void
ptimer_fire(void *arg)
{
        struct ptimer *pt = arg;
        struct proc *p = pt->pt_proc;
        int s = spin_lock(&p->p_siglock);

        if (pt->pt_callout == 0) {      /* disarmed on the way */
                spin_unlock(&p->p_siglock, s);
                return;
        }
        if (pt->pt_ival != 0) {
                pt->pt_when += pt->pt_ival;
                /* Expiries the callout ran too late for are overruns. */
                while (pt->pt_when <= lbolt) {
                        pt->pt_when += pt->pt_ival;
                        if (pt->pt_notify == TN_SIGNAL &&
                            pt->pt_overrun < TIMER_OVERRUN_MAX)
                                pt->pt_overrun++;
                        else if (pt->pt_notify == TN_WAIT)
                                pt->pt_fired++;
                }
                pt->pt_callout = timeout(ptimer_fire, pt,
                    (long)(pt->pt_when - lbolt) + 1);
        } else {
                pt->pt_callout = 0;
        }
        ptimer_notify(pt);
        spin_unlock(&p->p_siglock, s);
}

/*
 * From sig_take, p_siglock held: info, with si_code SI_TIMER, is being
 * taken. It gets its timer's overrun count, which timer_getoverrun then
 * gives, and the timer may signal again.
 */
void
ptimer_taken(struct proc *p, siginfo_t *info)
{
        struct ptimer *pt;

        if ((pt = ptimer_find(p, info->si_timerid)) == NULL ||
            pt->pt_notify != TN_SIGNAL || pt->pt_signo != info->si_signo)
                return;
        info->si_overrun = pt->pt_overrun;
        pt->pt_lastoverrun = pt->pt_overrun;
        pt->pt_overrun = 0;
        pt->pt_pending = 0;
}

/* --- Setting --- */

/*
 * Disarm pt. *leftp and *ivalp, if not NULL, get the ticks it had left
 * (0 if disarmed, 1 if due) and its interval.
 */
static void
ptimer_disarm(struct ptimer *pt, uint64_t *leftp, uint64_t *ivalp)
{
        struct proc *p = pt->pt_proc;
        uint64_t when, ival;
        toid_t id;
        int s = spin_lock(&p->p_siglock);

        id = pt->pt_callout;
        when = pt->pt_when;
        ival = pt->pt_ival;
        pt->pt_callout = 0;
        pt->pt_ival = 0;
        spin_unlock(&p->p_siglock, s);
        if (id != 0 && !untimeout(id))
                id = 0;                 /* it was firing: now done */
        if (leftp != NULL)
                *leftp = id == 0 ? 0 : when > lbolt ? when - lbolt : 1;
        if (ivalp != NULL)
                *ivalp = id != 0 ? ival : 0;
}

/* Arm pt to expire in ticks ticks (at least one), then every ival. */
static void
ptimer_arm(struct ptimer *pt, uint64_t ticks, uint64_t ival)
{
        struct proc *p = pt->pt_proc;
        int s;

        if (ticks == 0)
                ticks = 1;
        s = spin_lock(&p->p_siglock);
        pt->pt_ival = ival;
        pt->pt_when = lbolt + ticks;
        pt->pt_callout = timeout(ptimer_fire, pt, (long)ticks + 1);
        spin_unlock(&p->p_siglock, s);
}

/* Delete pt: disarmed, its waiters woken, its slot free. */
static void
ptimer_delete(struct ptimer *pt)
{
        struct proc *p = pt->pt_proc;
        int s;

        ptimer_disarm(pt, NULL, NULL);
        s = spin_lock(&p->p_siglock);
        pt->pt_inuse = 0;
        pt->pt_gen++;
        pt->pt_pending = 0;
        sv_broadcast(&pt->pt_sv);
        spin_unlock(&p->p_siglock, s);
}

/* At exec and exit: every timer goes. */
void
ptimer_exit(struct proc *p)
{
        struct ptimers *pts = p->p_timers;

        if (pts == NULL)
                return;
        for (int i = 0; i < TIMER_MAX; i++)
                if (pts->pts_timer[i].pt_inuse)
                        ptimer_delete(&pts->pts_timer[i]);
}

/* At the process's end, after ptimer_exit: the array goes. */
void
ptimer_free(struct proc *p)
{
        if (p->p_timers != NULL) {
                kmem_free(p->p_timers, sizeof(struct ptimers));
                p->p_timers = NULL;
        }
}

/* --- The calls --- */

/* p's timer array, made if need be; NULL if no memory. */
static struct ptimers *
ptimers_get(struct proc *p)
{
        struct ptimers *pts;

        if ((pts = __atomic_load_n(&p->p_timers, __ATOMIC_ACQUIRE)) != NULL)
                return pts;
        mutex_lock(&p->p_lock);
        if ((pts = p->p_timers) == NULL &&
            (pts = kmem_zalloc(sizeof(*pts), KM_SLEEP)) != NULL) {
                for (int i = 0; i < TIMER_MAX; i++) {
                        pts->pts_timer[i].pt_proc = p;
                        sv_init(&pts->pts_timer[i].pt_sv, "ptimer");
                }
                __atomic_store_n(&p->p_timers, pts, __ATOMIC_RELEASE);
        }
        mutex_unlock(&p->p_lock);
        return pts;
}

/*
 * timer_create(clock, how, signo, value): the id. With TN_IDVALUE, the
 * value is the id itself, as POSIX has it for a timer made without a
 * sigevent.
 */
int
sys_timer_create(const uint64_t *args, uint64_t *rv)
{
        struct proc *p = curproc;
        int clock = (int)args[0], how = (int)args[1] & ~TN_IDVALUE;
        int signo = (int)args[2];
        struct ptimers *pts;
        struct ptimer *pt = NULL;
        int s;

        if (clock == CLOCK_REALTIME_COARSE)
                clock = CLOCK_REALTIME;
        else if (clock == CLOCK_MONOTONIC_RAW ||
            clock == CLOCK_MONOTONIC_COARSE || clock == CLOCK_BOOTTIME)
                clock = CLOCK_MONOTONIC;
        if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC)
                return EINVAL;
        if (how != TN_NONE && how != TN_SIGNAL && how != TN_WAIT)
                return EINVAL;
        if (how == TN_SIGNAL && (signo <= 0 || signo > MAXSIG))
                return EINVAL;
        if ((pts = ptimers_get(p)) == NULL)
                return EAGAIN;
        s = spin_lock(&p->p_siglock);
        for (int i = 0; i < TIMER_MAX; i++) {
                if (!pts->pts_timer[i].pt_inuse) {
                        pt = &pts->pts_timer[i];
                        break;
                }
        }
        if (pt == NULL) {
                spin_unlock(&p->p_siglock, s);
                return EAGAIN;
        }
        pt->pt_inuse = 1;
        pt->pt_clock = clock;
        pt->pt_notify = how;
        pt->pt_signo = how == TN_SIGNAL ? signo : 0;
        pt->pt_value.sival_ptr = (void *)(uintptr_t)args[3];
        if ((args[1] & TN_IDVALUE) != 0)
                pt->pt_value.sival_int = ptimer_id(pt);
        pt->pt_callout = 0;
        pt->pt_ival = 0;
        pt->pt_pending = 0;
        pt->pt_overrun = 0;
        pt->pt_lastoverrun = 0;
        pt->pt_fired = 0;
        spin_unlock(&p->p_siglock, s);
        rv[0] = (uint64_t)ptimer_id(pt);
        return 0;
}

/* timer_settime(id, flags, const struct itimerspec *, struct itimerspec *) */
int
sys_timer_settime(const uint64_t *args, uint64_t *rv __unused)
{
        struct ptimer *pt = ptimer_find(curproc, (int64_t)args[0]);
        int64_t its[4], old[4];
        uint64_t ticks, ival, left, oival;
        int error;

        if (pt == NULL)
                return EINVAL;
        if ((error = copyin((const void *)(uintptr_t)args[2], its,
            sizeof(its))) != 0)
                return error;
        if ((error = ts_to_ticks(&its[0], &ival)) != 0)
                return error;
        if ((args[1] & TIMER_ABSTIME) != 0 && (its[2] != 0 || its[3] != 0)) {
                int64_t ns, now;

                if (its[2] < 0 || its[3] < 0 || its[3] >= NSEC)
                        return EINVAL;
                ns = its[2] * NSEC + its[3];
                now = clock_now(pt->pt_clock);
                if (ns <= now) {
                        its[2] = 0;
                        its[3] = 1;     /* past: due at once */
                } else {
                        its[2] = (ns - now) / NSEC;
                        its[3] = (ns - now) % NSEC;
                }
        }
        if ((error = ts_to_ticks(&its[2], &ticks)) != 0)
                return error;
        ptimer_disarm(pt, &left, &oival);
        if (ptimer_find(curproc, (int64_t)args[0]) != pt)
                return EINVAL;          /* deleted meanwhile */
        if (ticks != 0)
                ptimer_arm(pt, ticks, ival);
        if (args[3] != 0) {
                ticks_to_ts(oival, &old[0]);
                ticks_to_ts(left, &old[2]);
                return copyout(old, (void *)(uintptr_t)args[3], sizeof(old));
        }
        return 0;
}

/* timer_gettime(id, struct itimerspec *) */
int
sys_timer_gettime(const uint64_t *args, uint64_t *rv __unused)
{
        struct proc *p = curproc;
        struct ptimer *pt = ptimer_find(p, (int64_t)args[0]);
        uint64_t left, ival;
        int64_t its[4];
        int s;

        if (pt == NULL)
                return EINVAL;
        s = spin_lock(&p->p_siglock);
        if (ptimer_find(p, (int64_t)args[0]) != pt) {
                spin_unlock(&p->p_siglock, s);
                return EINVAL;
        }
        left = pt->pt_callout == 0 ? 0 :
            pt->pt_when > lbolt ? pt->pt_when - lbolt : 1;
        ival = pt->pt_callout != 0 ? pt->pt_ival : 0;
        spin_unlock(&p->p_siglock, s);
        ticks_to_ts(ival, &its[0]);
        ticks_to_ts(left, &its[2]);
        return copyout(its, (void *)(uintptr_t)args[1], sizeof(its));
}

/* timer_getoverrun(id): the last signal's overrun count. */
int
sys_timer_getoverrun(const uint64_t *args, uint64_t *rv)
{
        struct proc *p = curproc;
        struct ptimer *pt = ptimer_find(p, (int64_t)args[0]);
        int s, error = 0;

        if (pt == NULL)
                return EINVAL;
        s = spin_lock(&p->p_siglock);
        if (ptimer_find(p, (int64_t)args[0]) == pt)
                rv[0] = (uint64_t)pt->pt_lastoverrun;
        else
                error = EINVAL;
        spin_unlock(&p->p_siglock, s);
        return error;
}

/* timer_delete(id) */
int
sys_timer_delete(const uint64_t *args, uint64_t *rv __unused)
{
        struct ptimer *pt = ptimer_find(curproc, (int64_t)args[0]);

        if (pt == NULL)
                return EINVAL;
        ptimer_delete(pt);
        return 0;
}

/*
 * timer_wait(id): Belka's, for libc's SIGEV_THREAD. Waits for a TN_WAIT
 * timer to expire, and returns the expirations since the last call (at
 * least one); timer_getoverrun then gives one less. A signal ends the wait with EINTR (or restarts it); the
 * timer's deletion ends it with ECANCELED.
 */
int
sys_timer_wait(const uint64_t *args, uint64_t *rv)
{
        struct proc *p = curproc;
        struct ptimer *pt = ptimer_find(p, (int64_t)args[0]);
        uint64_t gen;
        int s, r;

        if (pt == NULL)
                return EINVAL;
        s = spin_lock(&p->p_siglock);
        if (ptimer_find(p, (int64_t)args[0]) != pt ||
            pt->pt_notify != TN_WAIT) {
                spin_unlock(&p->p_siglock, s);
                return EINVAL;
        }
        gen = pt->pt_gen;
        while (pt->pt_fired == 0) {
                if (sv_wait_sig(&pt->pt_sv, &p->p_siglock, s) != 0 &&
                    (r = sig_sleep_check()) != 0)
                        return r == 1 ? EINTR : ERESTART;
                s = spin_lock(&p->p_siglock);
                if (pt->pt_gen != gen) {
                        spin_unlock(&p->p_siglock, s);
                        return ECANCELED;
                }
        }
        rv[0] = pt->pt_fired;
        pt->pt_lastoverrun = pt->pt_fired - 1 < TIMER_OVERRUN_MAX ?
            (int)(pt->pt_fired - 1) : TIMER_OVERRUN_MAX;
        pt->pt_fired = 0;
        spin_unlock(&p->p_siglock, s);
        return 0;
}
