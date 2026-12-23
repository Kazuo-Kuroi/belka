/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * /proc control (<sys/procfs.h>, <sys/prtrace.h>): System V's stop and
 * run, the events that stop a process, its registers, its mappings, and
 * its address space through the file.
 *
 * A stop is the whole process's. The LWP that meets an event (a call's
 * entry or exit, a traced fault or signal, or a requested stop at its
 * next return to user mode) records why, wakes the waiters for a stop,
 * and parks; the others park as they reach a point where they may, as
 * for a job-control stop (lwp_park). PIOCRUN sets them all going.
 * SIGKILL is never traced, and ends any stop.
 *
 * The register ioctls and PRSTEP act on one LWP: the one that stopped,
 * or another chosen with PIOCSLWP that is parked (a choice each stop
 * forgets). Writing memory that the process may not write (text, for a
 * breakpoint) makes its own copy of a private page, which stays as the
 * mapping's protection says (S_OTHER, vm/seg.h).
 *
 * Opening a process's file for writing is control: the superuser, or
 * its owner while it runs with its own identity (real, effective and
 * saved ids the same). O_EXCL makes it the only control open. A
 * set-user-ID or set-group-ID exec under a tracer who is not the
 * superuser detaches the tracing, so the tracer's files see the
 * process gone.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/mman.h>
#include <sys/proc.h>
#include <sys/procfs.h>
#include <sys/prtrace.h>
#include <sys/signal.h>
#include <sys/systm.h>
#include <sys/ucontext.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include <machine/atomic.h>
#include <machine/md_var.h>
#include <machine/param.h>
#include <machine/vmparam.h>

#include <vm/as.h>
#include <vm/hat.h>
#include <vm/seg.h>
#include <vm/seg_vn.h>

#include "fs/procfs/prctl.h"

/* --- The object. --- */

static struct prtrace *
pt_alloc(void)
{
        struct prtrace *pt = kmem_zalloc(sizeof(*pt), KM_SLEEP);

        spinlock_init(&pt->pt_lock, "prtrace");
        sv_init(&pt->pt_sv, "prstop");
        pt->pt_ref = 1;
        return pt;
}

void
prctl_rele(struct prtrace *pt)
{
        if (atomic_dec_32_nv(&pt->pt_ref) == 0)
                kmem_free(pt, sizeof(*pt));
}

/* --- The stop, by the LWP that meets the event. --- */

/*
 * Stop p for why and what, as l: waiters woken, the other LWPs told to
 * park, and l parked until PIOCRUN (or SIGKILL). p_siglock held with
 * cookie s, and again on return; the new cookie returned.
 */
static int
pt_stop_locked(struct proc *p, struct lwp *l, int why, int what, int s)
{
        struct prtrace *pt = PRTRACE(p);
        int ps = spin_lock(&pt->pt_lock);

        pt->pt_stopped = 1;
        pt->pt_dstop = 0;
        pt->pt_why = why;
        pt->pt_what = what;
        pt->pt_lwp = l;
        pt->pt_sel = 0;
        pt->pt_steplwp = NULL;
        sv_broadcast(&pt->pt_sv);
        spin_unlock(&pt->pt_lock, ps);
        sig_recalc_all(p);
        sig_nudge_all(p);
        return lwp_park(p, l, s);
}

/*
 * Whether LWP l of p must park for its tracing: p is stopped or asked to
 * stop, or another LWP is taking a step (PRSTEP), which only it runs.
 * p_siglock held.
 */
int
prtrace_parks(const struct proc *p, const struct lwp *l)
{
        const struct prtrace *pt = PRTRACE(p);

        return pt != NULL && (pt->pt_stopped || pt->pt_dstop ||
            (pt->pt_steplwp != NULL && pt->pt_steplwp != l));
}

/* LWP l ends: if it was taking a step, the others run again. */
void
prtrace_lwp_exit(struct proc *p, struct lwp *l)
{
        struct prtrace *pt = PRTRACE(p);

        if (pt != NULL && pt->pt_steplwp == l) {
                pt->pt_steplwp = NULL;
                sig_recalc_all(p);
                sv_broadcast(&p->p_rendezsv);
        }
}

/*
 * At a return to user mode (sig_userret, p_siglock held): a requested
 * stop is taken here, by the first LWP to come. The new cookie.
 */
int
prtrace_userret(struct proc *p, struct lwp *l, int s)
{
        struct prtrace *pt = PRTRACE(p);

        if (pt != NULL && pt->pt_dstop && !pt->pt_stopped)
                s = pt_stop_locked(p, l, PR_REQUESTED, 0, s);
        return s;
}

/* A call's entry: 1 if the tracer said to abort it (EINTR). */
int
prtrace_sysentry(unsigned int code, const uint64_t *args)
{
        struct proc *p = curproc;
        struct prtrace *pt = PRTRACE(p);
        int s, abort;

        if (pt == NULL || code >= PRMAXSYS || !prismember(&pt->pt_entry, code))
                return 0;
        s = spin_lock(&p->p_siglock);
        pt->pt_syscall = (int)code;
        for (int i = 0; i < PRSYSARGS; i++)
                pt->pt_sysarg[i] = (int64_t)args[i];
        pt->pt_rval1 = pt->pt_rval2 = 0;
        pt->pt_errno = 0;
        pt->pt_abort = 0;
        s = pt_stop_locked(p, curlwp, PR_SYSENTRY, (int)code, s);
        abort = pt->pt_abort;
        pt->pt_abort = 0;
        spin_unlock(&p->p_siglock, s);
        return abort;
}

/* A call's exit, with its error and results. */
void
prtrace_sysexit(unsigned int code, int error, const uint64_t *rv)
{
        struct proc *p = curproc;
        struct prtrace *pt = PRTRACE(p);
        int s;

        if (pt == NULL || code >= PRMAXSYS || !prismember(&pt->pt_exit, code))
                return;
        s = spin_lock(&p->p_siglock);
        pt->pt_syscall = (int)code;
        pt->pt_errno = error;
        pt->pt_rval1 = (int64_t)rv[0];
        pt->pt_rval2 = (int64_t)rv[1];
        s = pt_stop_locked(p, curlwp, PR_SYSEXIT, (int)code, s);
        spin_unlock(&p->p_siglock, s);
}

/*
 * A signal about to be delivered (sig_userret, p_siglock held, cookie
 * *sp): if it is traced, stop, and deliver what the tracer leaves (0
 * for none, PRCSIG; another, PIOCSSIG).
 */
int
prtrace_signal(struct proc *p, struct lwp *l, int sig, int *sp)
{
        struct prtrace *pt = PRTRACE(p);

        if (pt == NULL || sig == SIGKILL ||
            (pt->pt_sigtrace & sigbit(sig)) == 0)
                return sig;
        pt->pt_cursig = sig;
        *sp = pt_stop_locked(p, l, PR_SIGNALLED, sig, *sp);
        if ((pt = PRTRACE(p)) == NULL)
                return sig;
        sig = pt->pt_cursig;
        pt->pt_cursig = 0;
        return sig;
}

/*
 * A fault in user mode (trap.c, interrupts enabled): if it is traced,
 * stop. 1 if the tracer cleared it (PRCFAULT, PIOCCFAULT), and no
 * signal is to be sent.
 */
int
prtrace_fault(int flt, uint64_t addr)
{
        struct proc *p = curproc;
        struct prtrace *pt;
        int s, cleared = 0;

        s = spin_lock(&p->p_siglock);
        if ((pt = PRTRACE(p)) == NULL || flt <= 0 || flt >= 128 ||
            !prismember(&pt->pt_fault, flt)) {
                spin_unlock(&p->p_siglock, s);
                return 0;
        }
        pt->pt_curflt = flt;
        pt->pt_fltaddr = addr;
        s = pt_stop_locked(p, curlwp, PR_FAULTED, flt, s);
        if ((pt = PRTRACE(p)) != NULL) {
                cleared = pt->pt_curflt == 0;
                pt->pt_curflt = 0;
        }
        spin_unlock(&p->p_siglock, s);
        return cleared;
}

/*
 * fork (call code): the child traced as the parent is, if PR_FORK is
 * set; if the call's exit is traced, the child stops there too, on its
 * way to user mode (prtrace_child_start).
 */
void
prtrace_fork(struct proc *parent, struct proc *child, unsigned int code)
{
        struct prtrace *ppt = PRTRACE(parent), *pt;

        child->p_prtrace = NULL;
        if (ppt == NULL || (ppt->pt_flags & PR_FORK) == 0)
                return;
        pt = pt_alloc();
        pt->pt_proc = child;
        pt->pt_flags = ppt->pt_flags & PR_FORK;
        pt->pt_sigtrace = ppt->pt_sigtrace;
        pt->pt_entry = ppt->pt_entry;
        pt->pt_exit = ppt->pt_exit;
        pt->pt_fault = ppt->pt_fault;
        if (code < PRMAXSYS && prismember(&pt->pt_exit, code)) {
                pt->pt_forkexit = (int)code;
                pt->pt_rval1 = (int64_t)parent->p_pid;
        }
        child->p_prtrace = pt;
}

/*
 * A forked child's first LWP on its way to user mode: the stop at the
 * fork's exit, with the child's results (the parent's id, and 1).
 */
void
prtrace_child_start(void)
{
        struct proc *p = curproc;
        struct prtrace *pt;
        int s = spin_lock(&p->p_siglock);

        if ((pt = PRTRACE(p)) != NULL && pt->pt_forkexit != 0) {
                pt->pt_syscall = pt->pt_forkexit;
                pt->pt_forkexit = 0;
                pt->pt_errno = 0;
                pt->pt_rval2 = 1;       /* pt_rval1: the parent's id */
                s = pt_stop_locked(p, curlwp, PR_SYSEXIT, pt->pt_syscall, s);
        }
        spin_unlock(&p->p_siglock, s);
}

/*
 * The tracing let go of p: at its exit, or at a set-id exec under an
 * unprivileged tracer. Waiters are woken and find it gone.
 */
void
prtrace_detach(struct proc *p)
{
        struct prtrace *pt;
        int s, ps;

        s = spin_lock(&p->p_siglock);
        if ((pt = PRTRACE(p)) == NULL) {
                spin_unlock(&p->p_siglock, s);
                return;
        }
        ps = spin_lock(&pt->pt_lock);
        pt->pt_proc = NULL;
        pt->pt_stopped = pt->pt_dstop = 0;
        pt->pt_lwp = NULL;
        sv_broadcast(&pt->pt_sv);
        spin_unlock(&pt->pt_lock, ps);
        p->p_prtrace = NULL;
        sig_recalc_all(p);
        sv_broadcast(&p->p_rendezsv);
        spin_unlock(&p->p_siglock, s);
        prctl_rele(pt);
}

/* --- /proc's side. --- */

/*
 * The process pid, if pt still traces it, with proctree_lock held (so
 * that it stays); NULL, the lock dropped, if it is gone.
 */
static struct proc *
pt_proc(pid_t pid, struct prtrace *pt)
{
        struct proc *p;

        mutex_lock(&proctree_lock);
        p = proc_find_locked(pid);
        if (p == NULL || p->p_stat == SIDL || p->p_stat == SZOMB ||
            (pt != NULL && PRTRACE(p) != pt)) {
                mutex_unlock(&proctree_lock);
                return NULL;
        }
        return p;
}

/*
 * Opening for control: the tracing object (made if need be), held for
 * the opener, in *ptp. 0, or an errno value.
 */
int
prctl_open(pid_t pid, int flags, struct cred *cr, struct prtrace **ptp)
{
        struct prtrace *pt, *made = NULL;
        struct proc *p;
        int s, error = 0;

        *ptp = NULL;
        if ((flags & FWRITE) == 0)
                return 0;
        for (;;) {
                if ((p = pt_proc(pid, NULL)) == NULL)
                        return ENOENT;
                if ((p->p_flags & P_SYSTEM) != 0) {
                        mutex_unlock(&proctree_lock);
                        error = EBUSY;
                        break;
                }
                if (!CRED_ISROOT(cr) &&
                    (p->p_cred->cr_uid != p->p_cred->cr_ruid ||
                    p->p_cred->cr_suid != p->p_cred->cr_ruid ||
                    p->p_cred->cr_gid != p->p_cred->cr_rgid ||
                    p->p_cred->cr_sgid != p->p_cred->cr_rgid)) {
                        mutex_unlock(&proctree_lock);
                        error = EPERM;
                        break;
                }
                s = spin_lock(&p->p_siglock);
                if ((pt = PRTRACE(p)) == NULL && made != NULL) {
                        made->pt_proc = p;
                        p->p_prtrace = pt = made;
                        made = NULL;
                }
                if (pt == NULL) {
                        /* Made without the locks, then tried again. */
                        spin_unlock(&p->p_siglock, s);
                        mutex_unlock(&proctree_lock);
                        made = pt_alloc();
                        continue;
                }
                if (pt->pt_excl || ((flags & FEXCL) != 0 &&
                    pt->pt_writers != 0)) {
                        error = EBUSY;
                } else {
                        pt->pt_writers++;
                        pt->pt_excl = (flags & FEXCL) != 0;
                        if (!CRED_ISROOT(cr))
                                pt->pt_flags |= PT_UNPRIV;
                        (void)atomic_inc_32_nv(&pt->pt_ref);
                        *ptp = pt;
                }
                spin_unlock(&p->p_siglock, s);
                mutex_unlock(&proctree_lock);
                break;
        }
        if (made != NULL)
                prctl_rele(made);
        return error;
}

/* Clear the events and set it running: PR_RLC's last close. */
static void
pt_clear_locked(struct proc *p, struct prtrace *pt)
{
        int ps = spin_lock(&pt->pt_lock);

        pt->pt_sigtrace = 0;
        premptyset(&pt->pt_entry);
        premptyset(&pt->pt_exit);
        premptyset(&pt->pt_fault);
        pt->pt_curflt = 0;
        pt->pt_flags &= ~(uint32_t)(PR_FORK | PR_RLC);
        pt->pt_stopped = pt->pt_dstop = 0;
        pt->pt_steplwp = NULL;
        spin_unlock(&pt->pt_lock, ps);
        sig_recalc_all(p);
        sv_broadcast(&p->p_rendezsv);
}

void
prctl_close(pid_t pid, struct prtrace *pt)
{
        struct proc *p;
        int s;

        if (pt == NULL)
                return;
        if ((p = pt_proc(pid, pt)) != NULL) {
                s = spin_lock(&p->p_siglock);
                pt->pt_excl = 0;
                if (--pt->pt_writers == 0 && (pt->pt_flags & PR_RLC) != 0)
                        pt_clear_locked(p, pt);
                spin_unlock(&p->p_siglock, s);
                mutex_unlock(&proctree_lock);
        }
        prctl_rele(pt);
}

/* p's status, for PIOCSTATUS and the stops. p_siglock held. */
static void
pt_status_locked(struct proc *p, const struct prtrace *pt,
    struct prstatus *st)
{
        struct lwp *l = pt != NULL && pt->pt_stopped && pt->pt_lwp != NULL ?
            pt->pt_lwp : p->p_lwps;

        memset(st, 0, sizeof(*st));
        st->pr_pid = p->p_pid;
        st->pr_ppid = p->p_parent != NULL ? p->p_parent->p_pid : 0;
        st->pr_pgrp = p->p_pgid;
        st->pr_sid = p->p_sid;
        st->pr_nlwp = p->p_nlwp;
        st->pr_sigpend = p->p_sigpend;
        for (struct lwp *t = p->p_lwps; t != NULL; t = t->l_next)
                st->pr_sigpend |= t->l_sigpend;
        if (l != NULL) {
                st->pr_sighold = l->l_sigmask;
                st->pr_lwpid = (int32_t)l->l_lwpid;
        }
        if (pt == NULL)
                return;
        st->pr_sigtrace = pt->pt_sigtrace;
        st->pr_flags = pt->pt_flags & (PR_FORK | PR_RLC);
        if (pt->pt_dstop)
                st->pr_flags |= PR_DSTOP;
        if (!pt->pt_stopped)
                return;
        st->pr_flags |= PR_STOPPED | PR_ISTOP;
        st->pr_why = (int16_t)pt->pt_why;
        st->pr_what = (int16_t)pt->pt_what;
        st->pr_cursig = pt->pt_cursig;
        if (pt->pt_why == PR_SYSENTRY || pt->pt_why == PR_SYSEXIT) {
                st->pr_syscall = pt->pt_syscall;
                st->pr_nsysarg = PRSYSARGS;
                for (int i = 0; i < PRSYSARGS; i++)
                        st->pr_sysarg[i] = pt->pt_sysarg[i];
                st->pr_rval1 = pt->pt_rval1;
                st->pr_rval2 = pt->pt_rval2;
                st->pr_errno = pt->pt_errno;
        }
        st->pr_curflt = pt->pt_curflt;
        if (pt->pt_curflt != 0)
                st->pr_fltaddr = pt->pt_fltaddr;
        if (l != NULL)
                md_get_gregs(l, st->pr_reg);
}

/*
 * The LWP the register ioctls and PRSTEP act on: PIOCSLWP's choice, or
 * the one that stopped. NULL unless p is stopped and that LWP stands
 * still (it stopped, or it is parked). p_siglock held.
 */
static struct lwp *
pt_lwp_locked(struct proc *p, const struct prtrace *pt)
{
        struct lwp *l;

        if (!pt->pt_stopped || pt->pt_lwp == NULL)
                return NULL;
        if (pt->pt_sel == 0)
                return pt->pt_lwp;
        for (l = p->p_lwps; l != NULL; l = l->l_next)
                if ((int32_t)l->l_lwpid == pt->pt_sel)
                        break;
        if (l == NULL || (l != pt->pt_lwp &&
            (l->l_flags & LW_QUIESCED) == 0))
                return NULL;
        return l;
}

/* Wait for a stop, then the status: 0, EINTR, or ENOENT if it went. */
static int
pt_wstop(pid_t pid, struct prtrace *pt, struct prstatus *st)
{
        struct proc *p;
        int ps, s;

        ps = spin_lock(&pt->pt_lock);
        while (pt->pt_proc != NULL && !pt->pt_stopped) {
                if (sv_wait_sig(&pt->pt_sv, &pt->pt_lock, ps) != 0)
                        return EINTR;
                ps = spin_lock(&pt->pt_lock);
        }
        spin_unlock(&pt->pt_lock, ps);
        if ((p = pt_proc(pid, pt)) == NULL)
                return ENOENT;
        s = spin_lock(&p->p_siglock);
        pt_status_locked(p, pt, st);
        spin_unlock(&p->p_siglock, s);
        mutex_unlock(&proctree_lock);
        return (st->pr_flags & PR_STOPPED) != 0 ? 0 : EAGAIN;
}

/* PIOCRUN: the stopped process set going, as run says. */
static int
pt_run_locked(struct proc *p, struct prtrace *pt, const struct prrun *run)
{
        struct lwp *l = NULL;
        int ps, error;

        if (!pt->pt_stopped)
                return EBUSY;
        /*
         * A step asked for before that ended otherwise (a signal, a
         * requested stop) is forgotten.
         */
        for (struct lwp *o = p->p_lwps; o != NULL; o = o->l_next) {
                if ((o->l_flags & LW_PRSTEP) != 0) {
                        o->l_flags &= ~LW_PRSTEP;
                        md_set_step(o, 0);
                }
        }
        /* The chosen LWP's step and resumption, checked before any change. */
        if (run != NULL &&
            (run->pr_flags & (PRSTEP | PRSVADDR | PRSOLO)) != 0) {
                if ((l = pt_lwp_locked(p, pt)) == NULL)
                        return EBUSY;
                if ((run->pr_flags & PRSVADDR) != 0 &&
                    (error = md_set_pc(l, run->pr_vaddr)) != 0)
                        return error;
                if ((run->pr_flags & PRSTEP) != 0) {
                        l->l_flags |= LW_PRSTEP;
                        md_set_step(l, 1);
                }
        }
        ps = spin_lock(&pt->pt_lock);
        if (run != NULL) {
                if ((run->pr_flags & PRCSIG) != 0)
                        pt->pt_cursig = 0;
                if ((run->pr_flags & PRCFAULT) != 0)
                        pt->pt_curflt = 0;
                if ((run->pr_flags & PRSTRACE) != 0)
                        pt->pt_sigtrace = run->pr_trace & ~sigbit(SIGKILL);
                if ((run->pr_flags & PRSFAULT) != 0)
                        pt->pt_fault = run->pr_fault;
                if ((run->pr_flags & PRSABORT) != 0 &&
                    pt->pt_why == PR_SYSENTRY)
                        pt->pt_abort = 1;
                if ((run->pr_flags & PRSTOP) != 0)
                        pt->pt_dstop = 1;
        }
        pt->pt_stopped = 0;
        pt->pt_lwp = NULL;
        /*
         * A step, or PRSOLO, runs the chosen LWP alone: the others stay
         * parked until the next stop.
         */
        pt->pt_steplwp = run != NULL &&
            (run->pr_flags & (PRSTEP | PRSOLO)) != 0 ? l : NULL;
        spin_unlock(&pt->pt_lock, ps);
        sig_recalc_all(p);
        sv_broadcast(&p->p_rendezsv);
        return 0;
}

static int
pt_setset(pid_t pid, struct prtrace *pt, int entry, uint64_t arg)
{
        sysset_t set;
        struct proc *p;
        int error, s;

        if ((error = copyin((const void *)(uintptr_t)arg, &set,
            sizeof(set))) != 0)
                return error;
        if ((p = pt_proc(pid, pt)) == NULL)
                return ENOENT;
        s = spin_lock(&p->p_siglock);
        if (entry)
                pt->pt_entry = set;
        else
                pt->pt_exit = set;
        spin_unlock(&p->p_siglock, s);
        mutex_unlock(&proctree_lock);
        return 0;
}

/*
 * p's address space, held, with proctree_lock dropped; NULL if it has
 * none (it is exiting).
 */
static struct as *
pt_as(struct proc *p)
{
        struct as *as = p->p_as;

        if (as != NULL)
                as_hold(as);
        mutex_unlock(&proctree_lock);
        return as;
}

/*
 * PIOCNMAP and PIOCMAP: how many mappings, or each of them and a last
 * one of zeros. A process that is not stopped may have changed them
 * between the two; PIOCMAP gives no more than it has room for.
 */
static int
pt_maps(pid_t pid, int count, void *uarg)
{
        struct prmap *map;
        struct proc *p;
        struct seg *seg;
        struct as *as;
        size_t n, i = 0;
        int error, v;

        if ((p = pt_proc(pid, NULL)) == NULL)
                return ENOENT;
        if ((as = pt_as(p)) == NULL)
                return ENOENT;
        n = as->a_nsegs;
        if (count) {
                as_free(as);
                v = (int)n;
                return copyout(&v, uarg, sizeof(v));
        }
        map = kmem_zalloc((n + 1) * sizeof(*map), KM_SLEEP);
        mutex_lock(&as->a_brklock);
        mraccess(&as->a_lock);
        for (seg = as->a_segs; seg != NULL && i < n; seg = seg->s_next, i++) {
                struct prmap *m = &map[i];
                struct vnode *vp;
                unsigned int prot;
                int shared;
                off_t off;

                m->pr_vaddr = seg->s_base;
                m->pr_size = seg->s_size;
                if (segvn_map_info(seg, &prot, &shared, &vp, &off)) {
                        m->pr_mflags = ((prot & PROT_READ) != 0 ? MA_READ :
                            0) | ((prot & PROT_WRITE) != 0 ? MA_WRITE : 0) |
                            ((prot & PROT_EXEC) != 0 ? MA_EXEC : 0) |
                            (shared ? MA_SHARED : 0) |
                            (vp == NULL ? MA_ANON : 0);
                        m->pr_off = vp != NULL ? off : 0;
                } else {
                        /* Device memory. */
                        m->pr_mflags = MA_READ | MA_WRITE | MA_SHARED;
                }
                if (as->a_brksize != 0 && as->a_brkbase >= seg->s_base &&
                    as->a_brkbase - seg->s_base < seg->s_size)
                        m->pr_mflags |= MA_BREAK;
                if (USRSTACK - 1 - seg->s_base < seg->s_size)
                        m->pr_mflags |= MA_STACK;
        }
        mrunlock(&as->a_lock);
        mutex_unlock(&as->a_brklock);
        as_free(as);
        error = copyout(map, uarg, (i + 1) * sizeof(*map));
        kmem_free(map, (n + 1) * sizeof(*map));
        return error;
}

/*
 * PIOCOPENM: the file mapped at an address, opened for reading in the
 * caller's process, if the caller may read it. The descriptor is
 * ioctl's value.
 */
static int
pt_openm(pid_t pid, void *uarg, int64_t *rvalp)
{
        struct vnode *vp = NULL, *mvp;
        struct proc *p;
        struct file *fp;
        struct seg *seg;
        struct as *as;
        unsigned int prot;
        uint64_t va;
        off_t off;
        int shared, fd, error;

        if ((error = copyin(uarg, &va, sizeof(va))) != 0)
                return error;
        if ((p = pt_proc(pid, NULL)) == NULL)
                return ENOENT;
        if ((as = pt_as(p)) == NULL)
                return ENOENT;
        mraccess(&as->a_lock);
        if ((seg = as_findseg(as, (vaddr_t)va)) != NULL &&
            segvn_map_info(seg, &prot, &shared, &mvp, &off) && mvp != NULL) {
                vp = mvp;
                VN_HOLD(vp);
        }
        mrunlock(&as->a_lock);
        as_free(as);
        if (vp == NULL)
                return EINVAL;
        if ((error = VOP_ACCESS(vp, VREAD, CRED())) != 0 ||
            (error = VOP_OPEN(&vp, FREAD, CRED())) != 0) {
                VN_RELE(vp);
                return error;
        }
        fp = falloc(vp, FREAD);
        if ((error = fd_alloc(curproc, fp, 0, &fd)) != 0) {
                frele(fp);
                return error;
        }
        *rvalp = fd;
        return 0;
}

/*
 * PIOCNLWP and PIOCGLWP: how many LWPs, or each of them and a last
 * prlwp of zeros. PIOCGLWP gives no more than PIOCNLWP said, if more
 * came between the two (the process was not stopped).
 */
static int
pt_lwps(pid_t pid, int count, void *uarg)
{
        struct prtrace *pt;
        struct prlwp *pl;
        struct proc *p;
        size_t n, i = 0;
        int error, s, v;

        if ((p = pt_proc(pid, NULL)) == NULL)
                return ENOENT;
        n = (size_t)p->p_nlwp;
        if (count) {
                mutex_unlock(&proctree_lock);
                v = (int)n;
                return copyout(&v, uarg, sizeof(v));
        }
        pl = kmem_zalloc((n + 1) * sizeof(*pl), KM_SLEEP);
        s = spin_lock(&p->p_siglock);
        pt = PRTRACE(p);
        for (struct lwp *l = p->p_lwps; l != NULL && i < n; l = l->l_next) {
                struct kthread *kt = l->l_kthread;

                pl[i].pr_lwpid = (int32_t)l->l_lwpid;
                if ((pt != NULL && pt->pt_stopped && l == pt->pt_lwp) ||
                    (l->l_flags & LW_QUIESCED) != 0)
                        pl[i].pr_flags |= PR_STOPPED;
                else if (kt != NULL && kt->kt_state == KT_SLEEP)
                        pl[i].pr_flags |= PR_ASLEEP;
                i++;
        }
        spin_unlock(&p->p_siglock, s);
        mutex_unlock(&proctree_lock);
        error = copyout(pl, uarg, (i + 1) * sizeof(*pl));
        kmem_free(pl, (n + 1) * sizeof(*pl));
        return error;
}

/* PIOCGFPREG and PIOCSFPREG: the chosen LWP's floating-point state. */
typedef char pt_fpregs_size[sizeof(prfpregset_t) == sizeof(fpregset_t) ?
    1 : -1];

static int
pt_fpregs(pid_t pid, struct prtrace *pt, int set, void *uarg)
{
        fpregset_t *fp = kmem_alloc(sizeof(*fp), KM_SLEEP);
        struct proc *p;
        struct lwp *l;
        int error = 0, s;

        if (set && (error = copyin(uarg, fp, sizeof(*fp))) != 0)
                goto out;
        if ((p = pt_proc(pid, pt)) == NULL) {
                error = ENOENT;
                goto out;
        }
        s = spin_lock(&p->p_siglock);
        if ((l = pt_lwp_locked(p, pt)) == NULL)
                error = EBUSY;
        else if (set)
                error = md_set_fpregs(l, fp);
        else
                md_get_fpregs(l, fp);
        spin_unlock(&p->p_siglock, s);
        mutex_unlock(&proctree_lock);
        if (error == 0 && !set)
                error = copyout(fp, uarg, sizeof(*fp));
out:
        kmem_free(fp, sizeof(*fp));
        return error;
}

/*
 * The ioctls: those that only look need no control open; the rest
 * need one (pt not NULL). *rvalp is ioctl's value (PIOCOPENM's).
 */
int
prctl_ioctl(pid_t pid, struct prtrace *pt, unsigned long cmd, uint64_t arg,
    int64_t *rvalp)
{
        void *uarg = (void *)(uintptr_t)arg;
        struct prstatus st;
        struct prrun run;
        struct proc *p;
        uint64_t mask;
        int64_t regs[PRNGREG];
        int error = 0, s, v;

        switch (cmd) {
        case PIOCSTATUS:
                if ((p = pt_proc(pid, NULL)) == NULL)
                        return ENOENT;
                s = spin_lock(&p->p_siglock);
                pt_status_locked(p, PRTRACE(p), &st);
                spin_unlock(&p->p_siglock, s);
                mutex_unlock(&proctree_lock);
                return copyout(&st, uarg, sizeof(st));
        case PIOCWSTOP:
        case PIOCSTOP:
                if (pt == NULL)
                        return EBADF;
                if (cmd == PIOCSTOP) {
                        if ((p = pt_proc(pid, pt)) == NULL)
                                return ENOENT;
                        s = spin_lock(&p->p_siglock);
                        if (!pt->pt_stopped) {
                                int ps = spin_lock(&pt->pt_lock);

                                pt->pt_dstop = 1;
                                spin_unlock(&pt->pt_lock, ps);
                                sig_recalc_all(p);
                                sig_nudge_all(p);
                        }
                        spin_unlock(&p->p_siglock, s);
                        mutex_unlock(&proctree_lock);
                }
                if ((error = pt_wstop(pid, pt, &st)) != 0)
                        return error;
                return arg != 0 ? copyout(&st, uarg, sizeof(st)) : 0;
        case PIOCGTRACE:
        case PIOCGENTRY:
        case PIOCGEXIT:
                if ((p = pt_proc(pid, NULL)) == NULL)
                        return ENOENT;
                {
                        struct prtrace *t = PRTRACE(p);
                        sysset_t set;

                        premptyset(&set);
                        mask = t != NULL ? t->pt_sigtrace : 0;
                        if (t != NULL)
                                set = cmd == PIOCGENTRY ? t->pt_entry :
                                    t->pt_exit;
                        mutex_unlock(&proctree_lock);
                        return cmd == PIOCGTRACE ?
                            copyout(&mask, uarg, sizeof(mask)) :
                            copyout(&set, uarg, sizeof(set));
                }
        case PIOCGFAULT:
                if ((p = pt_proc(pid, NULL)) == NULL)
                        return ENOENT;
                {
                        struct prtrace *t = PRTRACE(p);
                        fltset_t flt;

                        premptyset(&flt);
                        if (t != NULL)
                                flt = t->pt_fault;
                        mutex_unlock(&proctree_lock);
                        return copyout(&flt, uarg, sizeof(flt));
                }
        case PIOCNMAP:
        case PIOCMAP:
                return pt_maps(pid, cmd == PIOCNMAP, uarg);
        case PIOCOPENM:
                return pt_openm(pid, uarg, rvalp);
        case PIOCNLWP:
        case PIOCGLWP:
                return pt_lwps(pid, cmd == PIOCNLWP, uarg);
        default:
                break;
        }

        /* Control. */
        if (pt == NULL)
                return EBADF;
        switch (cmd) {
        case PIOCRUN:
                if (arg != 0 && (error = copyin(uarg, &run,
                    sizeof(run))) != 0)
                        return error;
                if ((p = pt_proc(pid, pt)) == NULL)
                        return ENOENT;
                s = spin_lock(&p->p_siglock);
                error = pt_run_locked(p, pt, arg != 0 ? &run : NULL);
                spin_unlock(&p->p_siglock, s);
                mutex_unlock(&proctree_lock);
                return error;
        case PIOCSTRACE:
                if ((error = copyin(uarg, &mask, sizeof(mask))) != 0)
                        return error;
                if ((p = pt_proc(pid, pt)) == NULL)
                        return ENOENT;
                s = spin_lock(&p->p_siglock);
                pt->pt_sigtrace = mask & ~sigbit(SIGKILL);
                spin_unlock(&p->p_siglock, s);
                mutex_unlock(&proctree_lock);
                return 0;
        case PIOCSENTRY:
        case PIOCSEXIT:
                return pt_setset(pid, pt, cmd == PIOCSENTRY, arg);
        case PIOCSFAULT:
        case PIOCCFAULT:
                {
                        fltset_t flt;

                        if (cmd == PIOCSFAULT && (error = copyin(uarg, &flt,
                            sizeof(flt))) != 0)
                                return error;
                        if ((p = pt_proc(pid, pt)) == NULL)
                                return ENOENT;
                        s = spin_lock(&p->p_siglock);
                        if (cmd == PIOCSFAULT)
                                pt->pt_fault = flt;
                        else
                                pt->pt_curflt = 0;
                        spin_unlock(&p->p_siglock, s);
                        mutex_unlock(&proctree_lock);
                        return 0;
                }
        case PIOCGFPREG:
        case PIOCSFPREG:
                return pt_fpregs(pid, pt, cmd == PIOCSFPREG, uarg);
        case PIOCSLWP:
                {
                        int32_t id;

                        if ((error = copyin(uarg, &id, sizeof(id))) != 0)
                                return error;
                        if ((p = pt_proc(pid, pt)) == NULL)
                                return ENOENT;
                        s = spin_lock(&p->p_siglock);
                        if (id != 0) {
                                struct lwp *l = p->p_lwps;

                                while (l != NULL && (int32_t)l->l_lwpid != id)
                                        l = l->l_next;
                                if (l == NULL)
                                        error = ESRCH;
                        }
                        if (error == 0)
                                pt->pt_sel = id;
                        spin_unlock(&p->p_siglock, s);
                        mutex_unlock(&proctree_lock);
                        return error;
                }
        case PIOCSSIG:
        case PIOCKILL:
        case PIOCUNKILL:
                if ((error = copyin(uarg, &v, sizeof(v))) != 0)
                        return error;
                if (v < 0 || v >= NSIG || (v == 0 && cmd != PIOCSSIG))
                        return EINVAL;
                if ((p = pt_proc(pid, pt)) == NULL)
                        return ENOENT;
                if (cmd == PIOCKILL) {
                        /* proctree_lock keeps it while it is signalled. */
                        psignal(p, v);
                        mutex_unlock(&proctree_lock);
                        return 0;
                }
                s = spin_lock(&p->p_siglock);
                if (cmd == PIOCSSIG) {
                        if (!pt->pt_stopped)
                                error = EBUSY;
                        else
                                pt->pt_cursig = v;
                } else {
                        p->p_sigpend &= ~sigbit(v);
                        for (struct lwp *t = p->p_lwps; t != NULL;
                            t = t->l_next)
                                t->l_sigpend &= ~sigbit(v);
                        sig_recalc_all(p);
                }
                spin_unlock(&p->p_siglock, s);
                mutex_unlock(&proctree_lock);
                return error;
        case PIOCSFORK:
        case PIOCRFORK:
        case PIOCSRLC:
        case PIOCRRLC:
                if ((p = pt_proc(pid, pt)) == NULL)
                        return ENOENT;
                s = spin_lock(&p->p_siglock);
                v = cmd == PIOCSFORK || cmd == PIOCRFORK ? PR_FORK : PR_RLC;
                if (cmd == PIOCSFORK || cmd == PIOCSRLC)
                        pt->pt_flags |= (uint32_t)v;
                else
                        pt->pt_flags &= ~(uint32_t)v;
                spin_unlock(&p->p_siglock, s);
                mutex_unlock(&proctree_lock);
                return 0;
        case PIOCGREG:
        case PIOCSREG:
                if (cmd == PIOCSREG && (error = copyin(uarg, regs,
                    sizeof(regs))) != 0)
                        return error;
                if ((p = pt_proc(pid, pt)) == NULL)
                        return ENOENT;
                s = spin_lock(&p->p_siglock);
                {
                        struct lwp *l = pt_lwp_locked(p, pt);

                        if (l == NULL)
                                error = EBUSY;
                        else if (cmd == PIOCGREG)
                                md_get_gregs(l, regs);
                        else
                                error = md_set_gregs(l, regs);
                }
                spin_unlock(&p->p_siglock, s);
                mutex_unlock(&proctree_lock);
                if (error == 0 && cmd == PIOCGREG)
                        error = copyout(regs, uarg, sizeof(regs));
                return error;
        default:
                return EINVAL;
        }
}

/*
 * The address space through the file: uio's offset is the address.
 * Each page is faulted in (written pages copied, if private) and kept
 * from the pager while it is copied. A page the process may not write
 * is written all the same if its mapping is private (S_OTHER): a
 * breakpoint in text. A page that cannot be had ends the transfer: EIO
 * if nothing was moved.
 */
int
prctl_rw(pid_t pid, struct prtrace *pt, struct uio *uio)
{
        struct proc *p;
        struct as *as;
        ssize_t start = uio->uio_resid;
        int error = 0;

        if (uio->uio_rw == UIO_WRITE && pt == NULL)
                return EBADF;
        if ((p = pt_proc(pid, NULL)) == NULL)
                return ENOENT;
        if ((as = p->p_as) == NULL) {
                mutex_unlock(&proctree_lock);
                return EIO;
        }
        as_hold(as);
        mutex_unlock(&proctree_lock);
        hat_softlock(as->a_hat, 1);
        while (uio->uio_resid > 0 && error == 0) {
                vaddr_t va = (vaddr_t)uio->uio_offset;
                size_t off = va & PAGEOFFSET, n = PAGESIZE - off;
                enum seg_rw rw = uio->uio_rw == UIO_READ ? S_READ : S_WRITE;
                unsigned int attr;
                paddr_t pa;
                int fc;

                if (n > (size_t)uio->uio_resid)
                        n = (size_t)uio->uio_resid;
                if (va >= VM_USER_MAX)
                        break;
                if ((fc = as_fault(as, va - off, rw)) == FC_PROT &&
                    rw == S_WRITE) {
                        /* Its own copy, mapped as before: not writable. */
                        fc = as_fault(as, va - off, S_OTHER);
                        rw = S_OTHER;
                }
                if (fc != FC_OK ||
                    !hat_probe(as->a_hat, va - off, &pa, &attr) ||
                    (rw == S_WRITE && (attr & HAT_WRITE) == 0))
                        break;
                error = uiomove((char *)phys_to_kva(pa) + off, n,
                    uio->uio_rw, uio);
        }
        hat_softlock(as->a_hat, -1);
        as_free(as);
        if (error == 0 && uio->uio_resid == start && start > 0)
                error = EIO;
        return error;
}
