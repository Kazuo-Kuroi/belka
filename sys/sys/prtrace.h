/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * A process's tracing through /proc (fs/procfs/prctl.c): the events
 * that stop it, and the stop it is in. Kernel only; <sys/procfs.h> is
 * the user's side.
 *
 * The state is its own object, held by the process (p_prtrace) and by
 * each /proc file opened to control it, so that a waiter for a stop
 * outlives the process: exit (or a set-user-ID exec under an
 * unprivileged tracer) detaches it (pt_proc NULL), and waiters see the
 * process gone.
 *
 * Locking: pt_lock, a spin lock, guards pt_proc, the stop and the
 * waiters on pt_sv. While the process exists, its p_siglock is taken
 * first: the stop's fields change only with both held, so either is
 * enough to read them. The event sets change under p_siglock and are
 * read without it at the points that test them.
 */

#ifndef _SYS_PRTRACE_H_
#define _SYS_PRTRACE_H_

#include <stdint.h>

#include <sys/procfs.h>
#include <sys/signal.h>
#include <sys/spinlock.h>
#include <sys/synch.h>

struct lwp;
struct proc;

struct prtrace {
        struct spinlock pt_lock;
        struct sv       pt_sv;          /* stopped, or gone */
        volatile uint32_t pt_ref;       /* the process's, each opener's */
        struct proc     *pt_proc;       /* NULL once detached */
        uint32_t        pt_flags;       /* PR_FORK, PR_RLC */
        uint32_t        pt_writers;     /* opens for control */
        int             pt_excl;        /* one opened with O_EXCL */
        uint64_t        pt_sigtrace;    /* traced signals, bit n - 1 */
        sysset_t        pt_entry;
        sysset_t        pt_exit;
        fltset_t        pt_fault;       /* traced faults */
        /* The stop. */
        int             pt_dstop;       /* asked for */
        int             pt_stopped;
        int             pt_why, pt_what;
        int             pt_cursig;
        int             pt_abort;       /* PRSABORT given */
        struct lwp      *pt_lwp;        /* the LWP that stopped */
        int             pt_syscall;
        int64_t         pt_sysarg[PRSYSARGS];
        int64_t         pt_rval1, pt_rval2;
        int             pt_errno;
        int             pt_curflt;      /* the fault stopped on, until cleared */
        uint64_t        pt_fltaddr;
        int32_t         pt_sel;         /* PIOCSLWP's LWP id; 0: pt_lwp */
        struct lwp      *pt_steplwp;    /* PRSTEP's LWP, alone running */
        int             pt_forkexit;    /* a child's fork exit stop, to take */
};

/* pt_flags beyond PR_FORK and PR_RLC: a tracer who is not the superuser. */
#define PT_UNPRIV       0x10000

#define PRTRACE(p)      ((struct prtrace *)(p)->p_prtrace)

/* The hooks, cheap when the process is not traced. */
int prtrace_sysentry(unsigned int, const uint64_t *);
void prtrace_sysexit(unsigned int, int, const uint64_t *);
int prtrace_signal(struct proc *, struct lwp *, int, int *);
int prtrace_userret(struct proc *, struct lwp *, int);
int prtrace_fault(int, uint64_t);
int prtrace_parks(const struct proc *, const struct lwp *);
void prtrace_lwp_exit(struct proc *, struct lwp *);
void prtrace_fork(struct proc *, struct proc *, unsigned int);
void prtrace_child_start(void);
void prtrace_detach(struct proc *);

#endif /* _SYS_PRTRACE_H_ */
