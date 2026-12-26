/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * Processes and LWPs, after the SVR4 model: a process owns the address
 * space, open files, directories, and credentials; its LWPs are what
 * run, each on a kthread of its own (see kern_lwp.c).
 *
 * Process 0 stands for the kernel. Kernel threads belong to it, and
 * processes the kernel starts (proc_spawn) are its children.
 *
 * Locking:
 * - proctree_lock (a mutex) protects the process tree, the pid hash,
 *   p_stat, and the wait information; p_waitsv is waited on with it.
 * - p_lock (a mutex) protects a process's directories, limits and
 *   blocking counters. The address space owns the break.
 * - p_fdt's fd_lock protects the descriptor table, which can be shared
 *   by separate processes. It precedes p_lock for resource-limit reads.
 * - p_as may be replaced only by the process itself (exec, exit), under
 *   proctree_lock, so its own LWP reads it without a lock and others
 *   (/proc) with proctree_lock.
 * - p_cred is replaced under p_lock and p_crlock; see <sys/cred.h>.
 * - p_siglock (a spin lock, since signals are posted from interrupts)
 *   protects the signal state of the process and of its LWPs: actions,
 *   pending signals and their information, masks and alternate stacks,
 *   and the stop state; and the LWP list and every LWP's l_flags. It
 *   ranks above sync object locks, so a poster can interrupt the LWP's
 *   sleep while holding it.
 */

#ifndef _SYS_PROC_H_
#define _SYS_PROC_H_

#include <stddef.h>
#include <stdint.h>

#include <sys/compiler.h>
#include <sys/resource.h>
#include <sys/signal.h>
#include <sys/spinlock.h>
#include <sys/synch.h>
#include <sys/types.h>

#include <machine/types.h>

struct as;
struct cred;
struct file;
struct fdt;
struct sharegroup;
struct kthread;
struct trapframe;
struct vnode;
struct prochandle;

#define PSCOMSIZ        16      /* command name, with its terminator */
#define PSARGSZ         80      /* the arguments, for /proc */
#define PID_MAX         30000   /* process ids are 1 to PID_MAX - 1 */
#define NOFILE_MAX      1024    /* open files per process */

/* A set of signals inside the kernel: bit (sig - 1). */
typedef uint64_t k_sigset_t;
#define sigbit(sig)     ((k_sigset_t)1 << ((sig) - 1))

struct lwp {
        struct kthread  *l_kthread;
        struct proc     *l_proc;
        struct lwp      *l_next;        /* p_lwps or p_lwpzombies */
        uint32_t        l_lwpid;
        int             l_flags;        /* LW_*, under p_siglock */
        struct trapframe *l_tf;         /* user registers */
        void            *l_fpu;         /* floating-point save area */
        uint64_t        l_fsbase;       /* LWP private data (%fs base) */
        struct cred     *l_cred;        /* held; see <sys/cred.h> */

        /* Signals, under p_siglock. */
        k_sigset_t      l_sigmask;      /* held */
        k_sigset_t      l_sigoldmask;   /* to restore after sigsuspend */
        int             l_sigsuspend;   /* l_sigoldmask is in use */
        uint64_t        l_altsp;        /* alternate signal stack */
        size_t          l_altsize;
        int             l_altflags;     /* SS_DISABLE, or 0 */
        k_sigset_t      l_sigpend;      /* directed at this LWP */
        siginfo_t       l_siginfo[NSIG];
        k_sigset_t      l_sigwait;      /* awaited in sigwait */
        int             l_timedout;     /* a timed wait ran out */
        uint32_t        l_schedgen;     /* p_schedgen taken up */
};

/* l_flags */
#define LW_DETACHED     0x0001  /* nobody will _lwp_wait for it */
#define LW_SUSPREQ      0x0002  /* to be suspended at the next chance */
#define LW_SUSPENDED    0x0004  /* suspended */
#define LW_DESTROY      0x0008  /* to exit at the next chance */
#define LW_QUIESCED     0x0010  /* parked for a rendezvous or a stop */
#define LW_EXITING      0x0020  /* a zombie still leaving its thread */
#define LW_PRSTEP       0x0040  /* /proc asked for one step (PRSTEP) */

/* A signal's action, as the kernel keeps it. */
struct ksigaction {
        uint64_t        ksa_handler;    /* SIG_DFL, SIG_IGN, or a handler */
        int             ksa_flags;
        k_sigset_t      ksa_mask;
};

/* p_stat */
#define SIDL            1       /* being created */
#define SRUN            2       /* has LWPs */
#define SZOMB           3       /* exited, waiting to be reaped */

/* p_lwpflags */
#define PL_SINGLE       0x0001  /* exit or exec: other LWPs are going */
#define PL_RENDEZ       0x0002  /* other LWPs are to park */
#define PL_CONTNOTIFY   0x0004  /* tell the parent of a continue */
#define PL_SPROC        0x0008  /* share-group member: no pthread creation */
#define PL_THREADED     0x0010  /* pthread model selected until exec */

/* p_trflags (kern/kern_trace.c, <sys/trace.h>) */
#define TRF_ON          0x01            /* a target of the session */
#define TRF_INHERIT     0x02            /* and its children too */

/* p_sigflags */
#define PS_JCTL         0x0001  /* tell the parent of stops (SIGCHLD) */
#define PS_NOCLDWAIT    0x0002  /* children leave no zombies */

/* p_flags */
#define P_NOWAIT        0x0001  /* freed at exit; nobody will wait */
#define P_SYSTEM        0x0002  /* process 0 */

struct proc {
        struct mutex    p_lock;
        pid_t           p_pid;
        int             p_stat;
        int             p_flags;

        /* The process tree, under proctree_lock. */
        struct proc     *p_parent;
        struct proc     *p_children;
        struct proc     *p_sibling;
        struct proc     *p_hnext;       /* pid hash */
        struct sv       p_waitsv;       /* a child changed state */
        int             p_wcode;        /* CLD_EXITED or CLD_KILLED */
        int             p_wdata;        /* exit status or signal */
        int             p_wstop;        /* a stop not yet waited for */
        int             p_wcont;        /* a continue not yet waited for */

        struct as       *p_as;
        struct cred     *p_cred;        /* see <sys/cred.h> */
        struct spinlock p_crlock;       /* the p_cred pointer */

        /*
         * Processor time in clock ticks, all of it and the part spent in
         * user mode: of the LWPs that have exited (p_siglock; the live
         * ones hold theirs in kt_ticks and kt_uticks), and of the
         * children reaped (proctree_lock).
         */
        uint64_t        p_ticks;
        uint64_t        p_uticks;
        uint64_t        p_cticks;
        uint64_t        p_cuticks;
        /*
         * Page faults resolved, and those that read a page in (from a
         * file or swap), counted as they happen (atomically); and the
         * reaped children's (proctree_lock). getrusage's ru_minflt is
         * the first less the second.
         */
        volatile uint64_t p_flt;
        volatile uint64_t p_majflt;
        uint64_t        p_cflt;
        uint64_t        p_cmajflt;

        /* LWPs, under p_siglock. */
        struct lwp      *p_lwps;        /* live */
        int             p_nlwp;
        int             p_lwpleaving;   /* unlinked, thread still on it */
        struct lwp      *p_lwpzombies;  /* exited, waiting for _lwp_wait */
        uint32_t        p_lwpnext;      /* next id */
        int             p_lwpflags;     /* PL_* */
        void            *p_prtrace;     /* /proc tracing (<sys/prtrace.h>) */
        uint32_t        p_trflags;      /* activity tracing: TRF_* */
        struct lwp      *p_single;      /* making the process single */
        struct lwp      *p_rendez;      /* asking for a rendezvous */
        int             p_nquiesced;    /* LWPs parked (LW_QUIESCED) */
        struct sv       p_lwpsv;        /* LWP state changed */
        struct sv       p_rendezsv;     /* parked LWPs wait here */

        /* Descriptor-table ownership; its contents have their own lock. */
        struct fdt      *p_fdt;         /* stable until single-threaded detach */
        struct sharegroup *p_sharegroup;
        struct proc     *p_shnext;
        unsigned int    p_shmask;
        uint64_t        p_shseen[4];
        vaddr_t         p_shstack;
        size_t          p_shstacksize;
        vaddr_t         p_sprocexited;  /* optional userspace retirement byte */
        /* The following control fields are under proctree_lock. */
        int             p_exitsig;
        int             p_abortsig;
        int             p_termchild;
        int             p_willexit;
        pid_t           p_unblockpid;
        uint64_t        p_unblockidentity;
        /* Blocking counters are under p_lock; unlocked reads are hints. */
        volatile int    p_blockwait;
        int             p_blockcredit;
        int             p_blocksleep;
        struct sv       p_blocksv;
        /* Under p_lock. */
        struct vnode    *p_cdir;
        struct vnode    *p_rdir;        /* NULL: the system root */
        mode_t          p_cmask;
        int             p_nice;         /* 0 to 2 * NZERO - 1 (p_siglock) */
        /* Scheduling class (kern_priocntl.c), under p_siglock. */
        int             p_schedcls;     /* SCHED_TS, SCHED_RR, SCHED_FIFO */
        int             p_rtpri;        /* RR, FIFO: 0 to RT_MAXPRI */
        int             p_tsuprilim;    /* TS: ts_uprilim */
        uint32_t        p_schedgen;     /* bumped at a class change */
        struct rlimit   p_rlimit[RLIM_NLIMITS];
        /* lbolt of the next processor time check, 0 for none; racy reads. */
        volatile uint64_t p_cpucheck;

        /* Process groups and sessions, under proctree_lock. */
        pid_t           p_pgid;
        uint64_t        p_identity;     /* stable across PID reuse */
        uint64_t        p_grpidentity;  /* stable while the group lives */
        pid_t           p_sid;
        /* Its process descriptors' shared state, or NULL (sys_pidfd.c). */
        struct prochandle *p_handle;

        /* Signals, under p_siglock. */
        struct spinlock p_siglock;
        struct ksigaction p_sigact[NSIG];
        k_sigset_t      p_sigpend;
        siginfo_t       p_siginfo[NSIG];
        unsigned int    p_signqueued;
        struct {
                struct lwp *sq_target; /* NULL for a process signal */
                siginfo_t sq_info;
        } p_sigqueue[SIGQUEUE_MAX];
        uint64_t        p_sigreturn;    /* the library's return trampoline */
        int             p_sigflags;     /* PS_* */
        int             p_stopped;      /* stopped by a signal */
        int             p_stopsig;
        struct sv       p_stopsv;       /* where a stopped LWP waits */
        struct sv       p_pausesv;      /* pause, sigsuspend */
        /* Interval timers, in ticks (kern_itimer.c). */
        int64_t         p_alarm;        /* ITIMER_REAL's callout, or 0 */
        uint64_t        p_alarm_when;   /* lbolt it fires at */
        uint64_t        p_alarm_ival;   /* its interval, or 0 */
        uint64_t        p_itvalue[2];   /* VIRTUAL, PROF: left, 0 if off */
        uint64_t        p_itival[2];    /* their intervals */
        struct ptimers  *p_timers;      /* POSIX timers (kern_ptimer.c) */

        char            p_comm[PSCOMSIZ];
        char            p_psargs[PSARGSZ];      /* argv at exec, joined */
        int64_t         p_start[2];     /* fork: seconds, ns since 1970 */
};

extern struct proc proc0;
extern struct proc *initproc;
extern struct mutex proctree_lock;

/* The process of the running thread: process 0 for kernel threads. */
struct proc *curproc_get(void);
#define curproc         (curproc_get())
struct lwp *curlwp_get(void);
#define curlwp          (curlwp_get())

void proc_init(void);
struct proc *proc_alloc(struct proc *);
void proc_free(struct proc *);
struct proc *proc_find(pid_t);
struct proc *proc_find_locked(pid_t);
void proc_iterate_locked(void (*)(struct proc *, void *), void *);
uint64_t proc_identity_locked(void);
/* kern_lwp.c */
void lwp_sysinit(void);
void lwp_sema_init(void);
int lwp_alloc(struct proc *, struct lwp **);
void lwp_free(struct lwp *);
struct lwp *lwp_find_locked(struct proc *, uint32_t);
void lwp_newthread(struct lwp *, void (*)(void *), void *);
void lwp_join_ts(struct lwp *, struct lwp *);
void lwp_run(struct lwp *);
void lwp_user_start(void *);
int lwp_park(struct proc *, struct lwp *, int);
int lwp_park_pending(const struct proc *, const struct lwp *);
void lwp_exit(void) __dead;
void lwp_free_zombies(struct proc *);
int proc_single(int);
int lwp_rendezvous(void);
void lwp_rendezvous_done(void);
void proc_reap_locked(struct proc *);
void proc_zombie_times(const struct proc *, siginfo_t *);
int proc_spawn(const char *, char *const[], char *const[], pid_t *);
int proc_spawn_init(const char *, char *const[], char *const[], pid_t *);
int proc_wait(pid_t, int *, int *);
/* kern_time.c */
uint64_t proc_ticks(struct proc *, uint64_t *);
void proc_exit(int, int) __dead;
void sproc_sync(struct proc *);
void sproc_publish(struct proc *, unsigned int);
void sproc_detach(struct proc *, int);
void sproc_drop_stack(struct proc *, struct as *);
void sproc_userret(void);
void sproc_unblock_on_exec(struct proc *);
void sproc_notify_exit(struct proc *);
unsigned int proc_count(void);

/* kern_sig.c */
void sig_proc_init(struct proc *, struct proc *);
void sig_exec(struct proc *);
int sigtoproc(struct proc *, int, const siginfo_t *);
int sigtolwp_locked(struct proc *, struct lwp *, int, const siginfo_t *);
void sig_lwp_exit_locked(struct lwp *);
void sig_recalc_lwp(struct proc *, struct lwp *);
void sig_recalc_all(struct proc *);
void sig_nudge_lwp(struct lwp *);
void sig_nudge_all(struct proc *);
k_sigset_t sig_mask_from_user(const sigset_t *);
void psignal(struct proc *, int);
void pgsignal(pid_t, int);
int pgrp_in_session(pid_t, pid_t);
int pgrp_orphaned(pid_t, int *);
void pgrp_orphan_check(pid_t);
int sig_held_or_ignored(int);
void trapsignal(int, int, uint64_t);
void sig_userret(void);
int sig_restart(int);
int sig_child_exit(struct proc *, int, int);
int sig_sleep_check(void);
int kill_proc_locked(struct proc *, int, const siginfo_t *);
void pidfd_exit(struct proc *);
void pidfd_free(struct proc *);
struct prochandle *proc_handle_hold(void);
void proc_handle_rele(struct prochandle *);
int proc_handle_exited(const struct prochandle *);
void proc_handle_signal(struct prochandle *, int, const siginfo_t *);
int sig_wait_mask(uint64_t);
void sig_wait_mask_end(int);
int lwp_timeout_ticks(uint64_t, long *);
int64_t lwp_timeout_start(long);
void lwp_timeout_stop(int64_t);
void itimer_exit(struct proc *);
int sigtoproc_locked(struct proc *, int, const siginfo_t *);
void ptimer_taken(struct proc *, siginfo_t *);

/* kern_exec.c */
struct execargs;
int exec_common(const char *, struct execargs *);
/*
 * Bytes of arguments and environment that exec takes, strings and their
 * NULs (ARG_MAX, which sysconf() reports). The stack must hold them with
 * a pointer to each: EXEC_MINSTACK in kern_exec.c.
 */
#define EXEC_ARGMAX     (256 * 1024)

struct execargs *execargs_alloc(void);
void execargs_free(struct execargs *);
int execargs_add(struct execargs *, const char *, int);
int execargs_copyin_vec(struct execargs *, char *const *, int);

/* kern_descrip.c */
int fd_alloc(struct proc *, struct file *, int, int *);
int fd_alloc_flags(struct proc *, struct file *, int, int, int *);
int fd_alloc_pair(struct proc *, struct file *[2], int, int [2]);
int fd_install(struct proc *, struct file *, int);
int fd_cloexec(struct proc *, int, int);
struct file *fd_get(struct proc *, int);
int fd_close(struct proc *, int);
void fd_dup_table(struct proc *, struct proc *);
void fd_init_table(struct proc *);
void fd_share_table(struct proc *, struct proc *);
void fd_close_all(struct proc *);
void fd_close_exec(struct proc *);

#endif /* _SYS_PROC_H_ */
