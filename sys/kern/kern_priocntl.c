/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * Scheduling control for processes: System V's priocntl (112), and
 * setpriority and getpriority (Belka's 282 and 283), on which renice
 * and libc's POSIX sched_* functions are built. See <sys/priocntl.h>
 * for the classes processes may be in, TS and RT.
 *
 * A process's class and parameters are its (p_schedcls, p_rtpri,
 * p_tsuprilim and p_nice, under p_siglock); fork copies them, and every
 * LWP follows them. A change of nice value reaches the time-share
 * weight at once (ts_setweight on every LWP). A change of class, or of
 * RT priority, bumps p_schedgen, and each LWP takes it up itself on its
 * way to user mode (sched_lwp_sync, from userret), so that no thread is
 * moved between classes while it runs elsewhere; a new LWP takes it up
 * before it first runs in user mode. An LWP back in TS from RT joins the
 * time-share job of another of its process's LWPs, so that they share
 * one balance again.
 *
 * Permission: the superuser may change any process; another user only
 * one whose real or effective user id is its own real or effective one,
 * and then may not make it more favoured (lower its nice value, raise
 * ts_upri past ts_uprilim, or raise ts_uprilim) nor touch RT.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/priocntl.h>
#include <sys/proc.h>
#include <sys/schedclass.h>
#include <sys/spinlock.h>
#include <sys/sysent.h>
#include <sys/systm.h>
#include <sys/wait.h>

#include <machine/cpu.h>

static const char *const pc_names[PC_NCLASS] = { "SYS", "TS", "RT" };

/* An RT priority on the dispatcher's scale: above time sharing, below
 * the kernel's threads. */
#define RT_GLOBAL(pri)  (PRI_TS_BOOST + 1 + (pri))

static int
nice_clamp(int n)
{
        return n < 0 ? 0 : n > 2 * NZERO - 1 ? 2 * NZERO - 1 : n;
}

/* --- Each LWP following its process --- */

/*
 * Give LWP l (the caller) its process's class and parameters, in
 * thread context. In TS it keeps its job if it was there already;
 * coming from RT, it joins another time-shared LWP's job.
 */
void
sched_lwp_sync(struct lwp *l)
{
        struct proc *p = l->l_proc;
        struct kthread *kt = l->l_kthread, *leader = NULL;
        int s, cls, rtpri, nice;

        s = spin_lock(&p->p_siglock);
        l->l_schedgen = p->p_schedgen;
        cls = p->p_schedcls;
        rtpri = p->p_rtpri;
        nice = p->p_nice;
        spin_unlock(&p->p_siglock, s);
        if (cls != SCHED_TS) {
                (void)kthread_setclass(kt, cls, RT_GLOBAL(rtpri));
                return;
        }
        if (kthread_getclass(kt) == SCHED_TS)
                return;
        (void)kthread_setclass(kt, SCHED_TS, TS_NICEWEIGHT(nice));
        /*
         * Another LWP of the process in TS, whose job to share. The
         * list is under p_siglock, and an LWP there keeps its thread;
         * the job is freed, if need be, after it is dropped.
         */
        s = spin_lock(&p->p_siglock);
        for (struct lwp *o = p->p_lwps; o != NULL; o = o->l_next) {
                if (o != l && o->l_kthread != NULL &&
                    kthread_getclass(o->l_kthread) == SCHED_TS) {
                        leader = o->l_kthread;
                        break;
                }
        }
        if (leader != NULL) {
                void *old = ts_join_defer(kt, leader);

                spin_unlock(&p->p_siglock, s);
                ts_job_free(old);
                return;
        }
        spin_unlock(&p->p_siglock, s);
}

/* The time-share weight for p's nice value, on every LWP. p_siglock. */
static void
sched_setweights(struct proc *p)
{
        for (struct lwp *l = p->p_lwps; l != NULL; l = l->l_next)
                if (l->l_kthread != NULL)
                        (void)ts_setweight(l->l_kthread,
                            TS_NICEWEIGHT(p->p_nice));
}

/* Make every LWP of p take up a change of class. p_siglock held. */
static void
sched_bump(struct proc *p)
{
        p->p_schedgen++;
        for (struct lwp *l = p->p_lwps; l != NULL; l = l->l_next) {
                if (l->l_kthread != NULL && l->l_kthread->kt_state ==
                    KT_ONPROC && l->l_kthread->kt_cpu != curcpu())
                        cpu_need_resched(l->l_kthread->kt_cpu);
        }
}

/* --- Which processes --- */

/* Whether cr may change t at all. */
static int
prio_permitted(const struct cred *cr, struct proc *t)
{
        const struct cred *tcr;
        int s, ok;

        if (CRED_ISROOT(cr))
                return 1;
        s = spin_lock(&t->p_crlock);
        tcr = t->p_cred;
        ok = cr->cr_ruid == tcr->cr_ruid || cr->cr_ruid == tcr->cr_uid ||
            cr->cr_uid == tcr->cr_ruid || cr->cr_uid == tcr->cr_uid;
        spin_unlock(&t->p_crlock, s);
        return ok;
}

/* Whether t is one of the processes (idtype, id) names. */
static int
prio_matches(struct proc *t, int idtype, int64_t id)
{
        const struct cred *tcr;
        int s, m = 0;

        if (t->p_stat == SZOMB || t->p_stat == SIDL ||
            (t->p_flags & P_SYSTEM) != 0)
                return 0;
        switch (idtype) {
        case P_PID:
                return t->p_pid == id;
        case P_PPID:
                return t->p_parent != NULL && t->p_parent->p_pid == id;
        case P_PGID:
                return t->p_pgid == id;
        case P_SID:
                return t->p_sid == id;
        case P_CID:
                return (t->p_schedcls == SCHED_TS ? PC_CID_TS : PC_CID_RT) ==
                    id;
        case P_UID:
        case P_GID:
                s = spin_lock(&t->p_crlock);
                tcr = t->p_cred;
                m = idtype == P_UID ? tcr->cr_uid == id : tcr->cr_gid == id;
                spin_unlock(&t->p_crlock, s);
                return m;
        case P_ALL:
                return t != initproc;
        }
        return 0;
}

/* The caller's own id for idtype, for P_MYID. */
static int64_t
prio_myid(int idtype)
{
        struct proc *p = curproc;

        switch (idtype) {
        case P_PID:
                return p->p_pid;
        case P_PPID:
                return p->p_parent != NULL ? p->p_parent->p_pid : 0;
        case P_PGID:
                return p->p_pgid;
        case P_SID:
                return p->p_sid;
        case P_CID:
                return p->p_schedcls == SCHED_TS ? PC_CID_TS : PC_CID_RT;
        case P_UID:
                return CRED()->cr_uid;
        case P_GID:
                return CRED()->cr_gid;
        }
        return 0;
}

/* --- setpriority and getpriority --- */

struct prioarg {
        int             pa_idtype;
        int64_t         pa_id;
        int             pa_nice;        /* set: the value; get: the least */
        struct cred     *pa_cred;
        int             pa_found;
        int             pa_done;
        int             pa_error;
};

static void
setprio_one(struct proc *t, void *arg)
{
        struct prioarg *pa = arg;
        int s;

        if (!prio_matches(t, pa->pa_idtype, pa->pa_id))
                return;
        pa->pa_found = 1;
        if (!prio_permitted(pa->pa_cred, t)) {
                pa->pa_error = EPERM;
                return;
        }
        s = spin_lock(&t->p_siglock);
        if (pa->pa_nice < t->p_nice && !CRED_ISROOT(pa->pa_cred)) {
                spin_unlock(&t->p_siglock, s);
                pa->pa_error = EACCES;
                return;
        }
        t->p_nice = pa->pa_nice;
        sched_setweights(t);
        spin_unlock(&t->p_siglock, s);
        pa->pa_done = 1;
}

static void
getprio_one(struct proc *t, void *arg)
{
        struct prioarg *pa = arg;

        if (!prio_matches(t, pa->pa_idtype, pa->pa_id))
                return;
        if (!pa->pa_found || t->p_nice < pa->pa_nice)
                pa->pa_nice = t->p_nice;
        pa->pa_found = 1;
}

/* setpriority's and getpriority's which and who, as an id type and id. */
static int
prio_which(int which, int64_t who, int *idtype, int64_t *id)
{
        switch (which) {
        case PRIO_PROCESS:
                *idtype = P_PID;
                break;
        case PRIO_PGRP:
                *idtype = P_PGID;
                break;
        case PRIO_USER:
                *idtype = P_UID;
                break;
        default:
                return EINVAL;
        }
        *id = who == 0 ? prio_myid(*idtype) : who;
        return 0;
}

/*
 * setpriority(which, who, prio): the nice value of every process named
 * becomes prio + NZERO, kept in range. ESRCH if none matched; EPERM if
 * none could be changed; EACCES if one would have been made more
 * favoured by a user not the superuser.
 */
int
sys_setpriority(const uint64_t *args, uint64_t *rv __unused)
{
        struct prioarg pa;
        int error;

        memset(&pa, 0, sizeof(pa));
        if ((error = prio_which((int)args[0], (int64_t)(int32_t)args[1],
            &pa.pa_idtype, &pa.pa_id)) != 0)
                return error;
        pa.pa_nice = nice_clamp((int)(int32_t)args[2] + NZERO);
        pa.pa_cred = CRED();
        mutex_lock(&proctree_lock);
        proc_iterate_locked(setprio_one, &pa);
        mutex_unlock(&proctree_lock);
        if (!pa.pa_found)
                return ESRCH;
        return pa.pa_done && pa.pa_error != EACCES ? 0 : pa.pa_error;
}

/*
 * getpriority(which, who): the least nice value of the processes named,
 * less NZERO; ESRCH if none matched.
 */
int
sys_getpriority(const uint64_t *args, uint64_t *rv)
{
        struct prioarg pa;
        int error;

        memset(&pa, 0, sizeof(pa));
        if ((error = prio_which((int)args[0], (int64_t)(int32_t)args[1],
            &pa.pa_idtype, &pa.pa_id)) != 0)
                return error;
        mutex_lock(&proctree_lock);
        proc_iterate_locked(getprio_one, &pa);
        mutex_unlock(&proctree_lock);
        if (!pa.pa_found)
                return ESRCH;
        rv[0] = (uint64_t)(int64_t)(pa.pa_nice - NZERO);
        return 0;
}

/* --- priocntl --- */

/* The parameters pc names, checked against cr, ready to give a process. */
struct pcset {
        int             ps_cls;         /* SCHED_TS, SCHED_RR, SCHED_FIFO */
        int             ps_upri;        /* TS; TS_NOCHANGE */
        int             ps_uprilim;     /* TS; TS_NOCHANGE */
        int             ps_rtpri;       /* RT; RT_NOCHANGE */
        int             ps_tq;          /* RT: 0 default, 1 none, -1 keep */
};

static int
pc_setparms_check(const pcparms_t *pc, struct pcset *ps, const struct cred *cr)
{
        memset(ps, 0, sizeof(*ps));
        if (pc->pc_cid == PC_CID_TS) {
                tsparms_t tp;

                memcpy(&tp, pc->pc_clparms, sizeof(tp));
                ps->ps_cls = SCHED_TS;
                ps->ps_upri = tp.ts_upri;
                ps->ps_uprilim = tp.ts_uprilim;
                if ((ps->ps_upri != TS_NOCHANGE && (ps->ps_upri <
                    -TS_MAXUPRI || ps->ps_upri > TS_MAXUPRI)) ||
                    (ps->ps_uprilim != TS_NOCHANGE && (ps->ps_uprilim <
                    -TS_MAXUPRI || ps->ps_uprilim > TS_MAXUPRI)))
                        return EINVAL;
                return 0;
        }
        if (pc->pc_cid == PC_CID_RT) {
                rtparms_t rp;

                memcpy(&rp, pc->pc_clparms, sizeof(rp));
                if (!CRED_ISROOT(cr))
                        return EPERM;
                if (rp.rt_pri != RT_NOCHANGE &&
                    (rp.rt_pri < 0 || rp.rt_pri > RT_MAXPRI))
                        return EINVAL;
                ps->ps_rtpri = rp.rt_pri;
                if (rp.rt_tqnsecs == RT_TQINF)
                        ps->ps_tq = 1;
                else if (rp.rt_tqnsecs == RT_TQDEF)
                        ps->ps_tq = 0;
                else if (rp.rt_tqnsecs == RT_NOCHANGE)
                        ps->ps_tq = -1;
                else if (rp.rt_tqnsecs < 0 || rp.rt_tqnsecs >= 1000000000 ||
                    (rp.rt_tqsecs == 0 && rp.rt_tqnsecs == 0))
                        return EINVAL;
                else
                        ps->ps_tq = 0;  /* a finite quantum: the slice */
                ps->ps_cls = SCHED_RR;
                return 0;
        }
        return EINVAL;
}

struct pcarg {
        int             pa_idtype;
        int64_t         pa_id;
        struct cred     *pa_cred;
        struct pcset    pa_set;
        int             pa_cid;         /* GETPARMS: the class asked */
        pcparms_t       pa_parms;       /* GETPARMS: the answer */
        pid_t           pa_pid;
        int             pa_best;
        int             pa_found;
        int             pa_done;
        int             pa_error;
};

/* Give t the parameters in ps. t's p_siglock is held. */
static int
pc_apply(struct proc *t, const struct pcset *ps, const struct cred *cr)
{
        int root = CRED_ISROOT(cr);

        if (ps->ps_cls == SCHED_TS) {
                int lim = t->p_tsuprilim, upri;

                if (ps->ps_uprilim != TS_NOCHANGE) {
                        if (ps->ps_uprilim > lim && !root)
                                return EPERM;
                        lim = ps->ps_uprilim;
                }
                upri = ps->ps_upri != TS_NOCHANGE ? ps->ps_upri :
                    t->p_schedcls == SCHED_TS ? NZERO - t->p_nice : 0;
                if (upri > lim) {
                        if (ps->ps_upri != TS_NOCHANGE && !root)
                                return EPERM;
                        upri = lim;
                }
                t->p_tsuprilim = lim;
                t->p_nice = nice_clamp(NZERO - upri);
                if (t->p_schedcls != SCHED_TS) {
                        t->p_schedcls = SCHED_TS;
                        sched_bump(t);
                }
                sched_setweights(t);
                return 0;
        }
        /* RT: the caller is the superuser, checked already. */
        {
                int cls = ps->ps_tq == 1 ? SCHED_FIFO : ps->ps_tq == 0 ?
                    SCHED_RR : t->p_schedcls != SCHED_TS ? t->p_schedcls :
                    SCHED_RR;
                int pri = ps->ps_rtpri != RT_NOCHANGE ? ps->ps_rtpri :
                    t->p_schedcls != SCHED_TS ? t->p_rtpri : 0;

                if (cls != t->p_schedcls || pri != t->p_rtpri) {
                        t->p_schedcls = cls;
                        t->p_rtpri = pri;
                        sched_bump(t);
                }
        }
        return 0;
}

static void
pc_set_one(struct proc *t, void *arg)
{
        struct pcarg *pa = arg;
        int s, error;

        if (!prio_matches(t, pa->pa_idtype, pa->pa_id))
                return;
        pa->pa_found = 1;
        if (!prio_permitted(pa->pa_cred, t)) {
                pa->pa_error = EPERM;
                return;
        }
        s = spin_lock(&t->p_siglock);
        error = pc_apply(t, &pa->pa_set, pa->pa_cred);
        spin_unlock(&t->p_siglock, s);
        if (error != 0)
                pa->pa_error = error;
        else
                pa->pa_done = 1;
}

/* t's parameters, and how favoured it is, for PC_GETPARMS. p_siglock. */
static int
pc_get(struct proc *t, pcparms_t *pc)
{
        memset(pc, 0, sizeof(*pc));
        if (t->p_schedcls == SCHED_TS) {
                tsparms_t tp;

                pc->pc_cid = PC_CID_TS;
                tp.ts_uprilim = (pri_t)t->p_tsuprilim;
                tp.ts_upri = (pri_t)(NZERO - t->p_nice);
                memcpy(pc->pc_clparms, &tp, sizeof(tp));
                return NZERO - t->p_nice;
        } else {
                rtparms_t rp;

                pc->pc_cid = PC_CID_RT;
                rp.rt_pri = (pri_t)t->p_rtpri;
                if (t->p_schedcls == SCHED_FIFO) {
                        rp.rt_tqsecs = 0;
                        rp.rt_tqnsecs = RT_TQINF;
                } else {
                        rp.rt_tqsecs = SCHED_SLICE / HZ;
                        rp.rt_tqnsecs = (SCHED_SLICE % HZ) *
                            (1000000000 / HZ);
                }
                memcpy(pc->pc_clparms, &rp, sizeof(rp));
                return 1000 + t->p_rtpri;
        }
}

/* The most favoured process named, of the class asked (any if none). */
static void
pc_get_one(struct proc *t, void *arg)
{
        struct pcarg *pa = arg;
        pcparms_t pc;
        int s, how;

        if (!prio_matches(t, pa->pa_idtype, pa->pa_id))
                return;
        s = spin_lock(&t->p_siglock);
        how = pc_get(t, &pc);
        spin_unlock(&t->p_siglock, s);
        if (pa->pa_cid != PC_CLNULL && pc.pc_cid != pa->pa_cid)
                return;
        if (!pa->pa_found || how > pa->pa_best) {
                pa->pa_best = how;
                pa->pa_parms = pc;
                pa->pa_pid = t->p_pid;
        }
        pa->pa_found = 1;
}

static int
pc_getclinfo(pcinfo_t *pi)
{
        memset(pi->pc_clinfo, 0, sizeof(pi->pc_clinfo));
        if (pi->pc_cid == PC_CID_TS) {
                tsinfo_t ti = { TS_MAXUPRI };

                memcpy(pi->pc_clinfo, &ti, sizeof(ti));
        } else if (pi->pc_cid == PC_CID_RT) {
                rtinfo_t ri = { RT_MAXPRI };

                memcpy(pi->pc_clinfo, &ri, sizeof(ri));
        } else if (pi->pc_cid != PC_CID_SYS) {
                return EINVAL;
        }
        memset(pi->pc_clname, 0, sizeof(pi->pc_clname));
        memcpy(pi->pc_clname, pc_names[pi->pc_cid],
            strlen(pc_names[pi->pc_cid]));
        return 0;
}

/*
 * priocntl(idtype, id, cmd, arg), System V's 112. PC_GETCID and
 * PC_GETCLINFO fill the pcinfo_t at arg and return the number of
 * classes; PC_SETPARMS gives the processes named the pcparms_t at arg;
 * PC_GETPARMS fills it from the most favoured of them in its class
 * (any, if PC_CLNULL) and returns that process's id.
 */
int
sys_priocntl(const uint64_t *args, uint64_t *rv)
{
        int idtype = (int)args[0], cmd = (int)args[2];
        int64_t id = (int64_t)(int32_t)args[1];
        void *uarg = (void *)(uintptr_t)args[3];
        struct pcarg pa;
        pcinfo_t pi;
        int error;

        switch (cmd) {
        case PC_GETCID:
                if ((error = copyin(uarg, &pi, sizeof(pi))) != 0)
                        return error;
                pi.pc_clname[PC_CLNMSZ - 1] = '\0';
                for (pi.pc_cid = 0; pi.pc_cid < PC_NCLASS; pi.pc_cid++)
                        if (strcmp(pi.pc_clname, pc_names[pi.pc_cid]) == 0)
                                break;
                if (pi.pc_cid == PC_NCLASS)
                        return EINVAL;
                (void)pc_getclinfo(&pi);
                rv[0] = PC_NCLASS;
                return copyout(&pi, uarg, sizeof(pi));
        case PC_GETCLINFO:
                if ((error = copyin(uarg, &pi, sizeof(pi))) != 0)
                        return error;
                if (pi.pc_cid < 0 || pi.pc_cid >= PC_NCLASS ||
                    (error = pc_getclinfo(&pi)) != 0)
                        return EINVAL;
                rv[0] = PC_NCLASS;
                return copyout(&pi, uarg, sizeof(pi));
        case PC_SETPARMS:
        case PC_GETPARMS:
                break;
        default:
                return EINVAL;
        }
        if (idtype != P_PID && idtype != P_PPID && idtype != P_PGID &&
            idtype != P_SID && idtype != P_CID && idtype != P_UID &&
            idtype != P_GID && idtype != P_ALL)
                return EINVAL;
        memset(&pa, 0, sizeof(pa));
        pa.pa_idtype = idtype;
        pa.pa_id = id == P_MYID ? prio_myid(idtype) : id;
        pa.pa_cred = CRED();
        if ((error = copyin(uarg, &pa.pa_parms, sizeof(pa.pa_parms))) != 0)
                return error;
        if (cmd == PC_SETPARMS) {
                if ((error = pc_setparms_check(&pa.pa_parms, &pa.pa_set,
                    pa.pa_cred)) != 0)
                        return error;
                mutex_lock(&proctree_lock);
                proc_iterate_locked(pc_set_one, &pa);
                mutex_unlock(&proctree_lock);
                if (!pa.pa_found)
                        return ESRCH;
                return pa.pa_done ? 0 : pa.pa_error;
        }
        pa.pa_cid = pa.pa_parms.pc_cid;
        if (pa.pa_cid != PC_CLNULL && pa.pa_cid != PC_CID_TS &&
            pa.pa_cid != PC_CID_RT)
                return EINVAL;
        mutex_lock(&proctree_lock);
        proc_iterate_locked(pc_get_one, &pa);
        mutex_unlock(&proctree_lock);
        if (!pa.pa_found)
                return ESRCH;
        rv[0] = (uint64_t)pa.pa_pid;
        return copyout(&pa.pa_parms, uarg, sizeof(pa.pa_parms));
}
