/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * /proc control (<sys/procfs.h>, <sys/prtrace.h>): System V's stop and
 * run, the events that stop a process, its registers, and its address
 * space through the file.
 *
 * A stop is the whole process's. The LWP that meets an event (a call's
 * entry or exit, a traced signal about to be delivered, or a requested
 * stop at its next return to user mode) records why, wakes the waiters
 * for a stop, and parks; the others park as they reach a point where
 * they may, as for a job-control stop (lwp_park). PIOCRUN sets them
 * all going. SIGKILL is never traced, and ends any stop.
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
#include <sys/proc.h>
#include <sys/procfs.h>
#include <sys/prtrace.h>
#include <sys/signal.h>
#include <sys/systm.h>
#include <sys/uio.h>

#include <machine/atomic.h>
#include <machine/md_var.h>
#include <machine/param.h>
#include <machine/vmparam.h>

#include <vm/as.h>
#include <vm/hat.h>
#include <vm/seg.h>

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
        sv_broadcast(&pt->pt_sv);
        spin_unlock(&pt->pt_lock, ps);
        sig_recalc_all(p);
        sig_nudge_all(p);
        return lwp_park(p, l, s);
}

/* Whether p's LWPs must park for its tracing. p_siglock held. */
int
prtrace_parks(const struct proc *p)
{
        const struct prtrace *pt = PRTRACE(p);

        return pt != NULL && (pt->pt_stopped || pt->pt_dstop);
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

/* fork: the child traced as the parent is, if PR_FORK is set. */
void
prtrace_fork(struct proc *parent, struct proc *child)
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
        child->p_prtrace = pt;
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
        pt->pt_flags &= ~(uint32_t)(PR_FORK | PR_RLC);
        pt->pt_stopped = pt->pt_dstop = 0;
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
        if (l != NULL)
                md_get_gregs(l, st->pr_reg);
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
        int ps;

        if (!pt->pt_stopped)
                return EBUSY;
        ps = spin_lock(&pt->pt_lock);
        if (run != NULL) {
                if ((run->pr_flags & PRCSIG) != 0)
                        pt->pt_cursig = 0;
                if ((run->pr_flags & PRSTRACE) != 0)
                        pt->pt_sigtrace = run->pr_trace & ~sigbit(SIGKILL);
                if ((run->pr_flags & PRSABORT) != 0 &&
                    pt->pt_why == PR_SYSENTRY)
                        pt->pt_abort = 1;
                if ((run->pr_flags & PRSTOP) != 0)
                        pt->pt_dstop = 1;
        }
        pt->pt_stopped = 0;
        pt->pt_lwp = NULL;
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
 * The ioctls: those that only look need no control open; the rest
 * need one (pt not NULL).
 */
int
prctl_ioctl(pid_t pid, struct prtrace *pt, unsigned long cmd, uint64_t arg)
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
                if (!pt->pt_stopped || pt->pt_lwp == NULL)
                        error = EBUSY;
                else if (cmd == PIOCGREG)
                        md_get_gregs(pt->pt_lwp, regs);
                else
                        error = md_set_gregs(pt->pt_lwp, regs);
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
 * from the pager while it is copied. A page that cannot be had ends the
 * transfer: EIO if nothing was moved.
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

                if (n > (size_t)uio->uio_resid)
                        n = (size_t)uio->uio_resid;
                if (va >= VM_USER_MAX || as_fault(as, va - off, rw) != FC_OK ||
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
