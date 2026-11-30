/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * Process activity tracing: per-CPU rings of events, read through
 * /dev/trace (<sys/trace.h>).
 *
 * Each CPU writes its own ring, with interrupts off and the ring's spin
 * lock held, stamping the record while it holds it; the reader drains
 * a ring under the same lock. A record that does not fit is counted
 * lost, and the count goes in a TR_LOST record when there is room. A
 * read ends with a TR_PROGRESS record for each CPU, stamped under its
 * lock after the drain: every record of that CPU's before it has been
 * read.
 *
 * Events come from hooks that test tr_active first: system calls (the
 * dispatcher), signals sent and delivered, threads made runnable and
 * switched (the scheduler, with its locks held: the ring lock is the
 * innermost), fork, exec and exit, and disk transfers. A process is
 * traced if it is a target (p_trflags), or in a whole-system session if
 * it is not the reader's. System call data is copied before the ring
 * is touched (copyin may fault), within the session's limit: the
 * strings, buffers and structures the descriptor table names.
 *
 * Session state changes under tr_lock (a mutex). Ending a session
 * clears tr_active, waits for every CPU to have left any write (a call
 * to all of them: writers run with interrupts off), and only then frees
 * the rings.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/blkdev.h>
#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/smp.h>
#include <sys/spinlock.h>
#include <sys/stat.h>
#include <sys/synch.h>
#include <sys/syscall.h>
#include <sys/systm.h>
#include <sys/time.h>
#include <sys/trace.h>
#include <sys/uio.h>

#include <machine/cpu.h>
#include <machine/intr.h>
#include <machine/param.h>

#define TR_RINGSIZE     (256 * 1024)
#define TR_BOUNCE       TR_READMIN
#define TR_WAIT         (HZ / 10)       /* a read's wait for records */
#define TR_RECMAX       (sizeof(struct tr_rec) + sizeof(struct tr_sys) + \
                            3 * (sizeof(struct tr_data) + TR_DATAMAX))

struct tr_ring {
        struct spinlock rg_lock;
        uint8_t         *rg_buf;
        uint64_t        rg_head;        /* bytes ever written */
        uint64_t        rg_tail;        /* bytes ever read */
        uint64_t        rg_lost;        /* not yet reported */
};

volatile int tr_active;
static struct mutex tr_lock;
static struct tr_ring tr_rings[MAXCPUS];
static unsigned int tr_nrings;
static uint32_t tr_classes, tr_sflags, tr_datalimit;
static pid_t tr_reader;
static int tr_configured;               /* TR_CONFIG read yet */
static struct sema tr_wake;

void
trace_init(void)
{
        mutex_init(&tr_lock, "trace");
        sema_init(&tr_wake, 0, "trace");
        for (int i = 0; i < MAXCPUS; i++)
                spinlock_init(&tr_rings[i].rg_lock, "trring");
}

/* --- Writing. --- */

static void
rg_put(struct tr_ring *rg, const void *p, size_t len)
{
        const uint8_t *s = p;

        for (size_t i = 0; i < len; i++)
                rg->rg_buf[(rg->rg_head + i) % TR_RINGSIZE] = s[i];
        rg->rg_head += len;
}

/*
 * A record of type with len bytes of payload (in two parts, a and b),
 * on this CPU. Any context.
 */
static void
tr_emit2(int type, const void *a, size_t alen, const void *b, size_t blen)
{
        size_t len = (sizeof(struct tr_rec) + alen + blen + 7) & ~(size_t)7;
        static const uint8_t zero[8];
        struct tr_ring *rg;
        struct tr_rec rec;
        int s = splhi(), ls;

        if (!tr_active) {
                splx(s);
                return;
        }
        rg = &tr_rings[curcpu()->ci_cpuid];
        ls = spin_lock(&rg->rg_lock);
        if (rg->rg_buf == NULL) {
                spin_unlock(&rg->rg_lock, ls);
                splx(s);
                return;
        }
        rec.tr_cpu = (uint16_t)curcpu()->ci_cpuid;
        rec.tr_flags = 0;
        if (rg->rg_lost != 0 && TR_RINGSIZE - (rg->rg_head - rg->rg_tail) >=
            sizeof(rec) + sizeof(struct tr_lost)) {
                struct tr_lost tl = { rg->rg_lost };

                rec.tr_type = TR_LOST;
                rec.tr_len = (uint16_t)(sizeof(rec) + sizeof(tl));
                rec.tr_time = gethrtime();
                rg_put(rg, &rec, sizeof(rec));
                rg_put(rg, &tl, sizeof(tl));
                rg->rg_lost = 0;
        }
        if (len > UINT16_MAX ||
            TR_RINGSIZE - (rg->rg_head - rg->rg_tail) < len) {
                rg->rg_lost++;
        } else {
                rec.tr_type = (uint16_t)type;
                rec.tr_len = (uint16_t)len;
                rec.tr_time = gethrtime();
                rg_put(rg, &rec, sizeof(rec));
                rg_put(rg, a, alen);
                rg_put(rg, b, blen);
                rg_put(rg, zero, len - sizeof(rec) - alen - blen);
        }
        spin_unlock(&rg->rg_lock, ls);
        splx(s);
}

static void
tr_emit(int type, const void *p, size_t len)
{
        tr_emit2(type, p, len, NULL, 0);
}

/* Whether p's events of class are wanted. */
static int
tr_wants(const struct proc *p, uint32_t class)
{
        if (!tr_active || (tr_classes & class) == 0 || p == NULL)
                return 0;
        if ((p->p_trflags & TRF_ON) != 0)
                return 1;
        return (tr_sflags & TRS_ALL) != 0 && p->p_pid != tr_reader;
}

static void
who(struct tr_who *w, const struct kthread *kt)
{
        const struct lwp *l = kt != NULL ? kt->kt_lwp : NULL;

        w->tw_tid = kt != NULL ? kt->kt_id : 0;
        w->tw_pid = l != NULL ? l->l_proc->p_pid : 0;
        w->tw_lwpid = l != NULL ? (int32_t)l->l_lwpid : 0;
}

/* --- System calls. --- */

/* What each call's pointers point to, for the data copied with it. */
enum { K_STR, K_IN, K_OUTRV, K_OUTSTAT };
static const struct tr_argdesc {
        uint16_t        ad_code;
        uint8_t         ad_arg;
        uint8_t         ad_kind;
        int8_t          ad_lenarg;      /* K_IN, K_OUTRV: the length's arg */
} tr_args[] = {
        { SYS_read, 1, K_OUTRV, 2 }, { SYS_write, 1, K_IN, 2 },
        { SYS_pread, 1, K_OUTRV, 2 }, { SYS_pwrite, 1, K_IN, 2 },
        { SYS_open, 0, K_STR, 0 }, { SYS_creat, 0, K_STR, 0 },
        { SYS_openat, 1, K_STR, 0 }, { SYS_unlink, 0, K_STR, 0 },
        { SYS_unlinkat, 1, K_STR, 0 }, { SYS_chdir, 0, K_STR, 0 },
        { SYS_chmod, 0, K_STR, 0 }, { SYS_chown, 0, K_STR, 0 },
        { SYS_access, 0, K_STR, 0 }, { SYS_faccessat, 1, K_STR, 0 },
        { SYS_execve, 0, K_STR, 0 }, { SYS_mkdir, 0, K_STR, 0 },
        { SYS_mkdirat, 1, K_STR, 0 }, { SYS_rmdir, 0, K_STR, 0 },
        { SYS_rename, 0, K_STR, 0 }, { SYS_rename, 1, K_STR, 0 },
        { SYS_renameat, 1, K_STR, 0 }, { SYS_renameat, 3, K_STR, 0 },
        { SYS_link, 0, K_STR, 0 }, { SYS_link, 1, K_STR, 0 },
        { SYS_symlink, 0, K_STR, 0 }, { SYS_symlink, 1, K_STR, 0 },
        { SYS_readlink, 0, K_STR, 0 }, { SYS_readlink, 1, K_OUTRV, 2 },
        { SYS_readlinkat, 1, K_STR, 0 }, { SYS_readlinkat, 2, K_OUTRV, 3 },
        { SYS_stat, 0, K_STR, 0 }, { SYS_stat, 1, K_OUTSTAT, 0 },
        { SYS_lstat, 0, K_STR, 0 }, { SYS_lstat, 1, K_OUTSTAT, 0 },
        { SYS_fstat, 1, K_OUTSTAT, 0 }, { SYS_fstatat, 1, K_STR, 0 },
        { SYS_fstatat, 2, K_OUTSTAT, 0 }, { SYS_statvfs, 0, K_STR, 0 },
        { SYS_mount, 0, K_STR, 0 }, { SYS_mount, 1, K_STR, 0 },
};

/*
 * The data of a call's pointers into buf (of len bytes): at entry (out
 * 0) what goes in, at exit (out 1, if it succeeded) what came out. The
 * bytes used; *ndata the tr_data written.
 */
static size_t
tr_gather(unsigned int code, const uint64_t *args, const uint64_t *rv,
    int out, uint8_t *buf, size_t len, uint16_t *ndata)
{
        size_t used = 0;

        *ndata = 0;
        for (size_t i = 0; i < sizeof(tr_args) / sizeof(tr_args[0]); i++) {
                const struct tr_argdesc *ad = &tr_args[i];
                struct tr_data td;
                uint64_t uaddr = args[ad->ad_arg], total;
                size_t n, room;

                if (ad->ad_code != code || uaddr == 0 ||
                    (ad->ad_kind == K_OUTRV || ad->ad_kind == K_OUTSTAT) !=
                    (out != 0))
                        continue;
                switch (ad->ad_kind) {
                case K_IN:
                        total = args[ad->ad_lenarg];
                        break;
                case K_OUTRV:
                        total = rv[0] < args[ad->ad_lenarg] ? rv[0] :
                            args[ad->ad_lenarg];
                        break;
                case K_OUTSTAT:
                        total = sizeof(struct stat);
                        break;
                default:
                        total = tr_datalimit;
                        break;
                }
                room = len - used;
                if (room < sizeof(td) + 8)
                        break;
                n = total < tr_datalimit ? (size_t)total : tr_datalimit;
                if (n > room - sizeof(td))
                        n = room - sizeof(td);
                td.td_argno = ad->ad_arg;
                td.td_dir = out ? TRD_OUT : TRD_IN;
                td.td_total = (uint32_t)(total > UINT32_MAX ? UINT32_MAX :
                    total);
                if (ad->ad_kind == K_STR) {
                        size_t got = 0;

                        td.td_dir |= TRD_STRING;
                        if (copyinstr((const char *)(uintptr_t)uaddr,
                            (char *)buf + used + sizeof(td), n, &got) != 0 &&
                            got == 0)
                                continue;       /* unreadable: the value */
                        n = got > 0 ? got - 1 : 0;
                        td.td_total = (uint32_t)n;
                } else if (n > 0 && copyin((const void *)(uintptr_t)uaddr,
                    buf + used + sizeof(td), n) != 0) {
                        continue;
                }
                td.td_len = (uint16_t)n;
                memcpy(buf + used, &td, sizeof(td));
                used += (sizeof(td) + n + 7) & ~(size_t)7;
                (*ndata)++;
        }
        return used;
}

static void
tr_sys(int type, unsigned int code, int error, const uint64_t *args,
    const uint64_t *rv)
{
        uint8_t *data = NULL;
        struct tr_sys ts;
        size_t used = 0;

        memset(&ts, 0, sizeof(ts));
        who(&ts.ts_who, curthread);
        ts.ts_code = code;
        ts.ts_nargs = 6;
        for (int i = 0; i < 6; i++)
                ts.ts_arg[i] = (int64_t)args[i];
        if (type == TR_SYSEXIT) {
                ts.ts_error = error == ERESTART || error == EJUSTRETURN ? 0 :
                    error;
                ts.ts_restart = error == ERESTART;
                ts.ts_rval[0] = (int64_t)rv[0];
                ts.ts_rval[1] = (int64_t)rv[1];
        }
        if (tr_datalimit > 0 && (type == TR_SYSENTER || error == 0)) {
                size_t cap = 3 * (sizeof(struct tr_data) + tr_datalimit + 8);

                data = kmem_alloc(cap, KM_SLEEP);
                used = tr_gather(code, args, rv, type == TR_SYSEXIT, data,
                    cap, &ts.ts_ndata);
        }
        tr_emit2(type, &ts, sizeof(ts), data, used);
        if (data != NULL)
                kmem_free(data, 3 * (sizeof(struct tr_data) + tr_datalimit +
                    8));
}

void
tr_sysenter(unsigned int code, const uint64_t *args)
{
        if (tr_wants(curproc, TRC_SYSCALL))
                tr_sys(TR_SYSENTER, code, 0, args, NULL);
}

void
tr_sysexit(unsigned int code, int error, const uint64_t *args,
    const uint64_t *rv)
{
        if (tr_wants(curproc, TRC_SYSCALL))
                tr_sys(TR_SYSEXIT, code, error, args, rv);
}

/* --- Signals, scheduling, processes, disks. --- */

void
tr_sigsend(struct proc *to, int sig)
{
        struct tr_sig tg;

        if (!tr_wants(curproc, TRC_SIGNAL) && !tr_wants(to, TRC_SIGNAL))
                return;
        memset(&tg, 0, sizeof(tg));
        who(&tg.tg_who, curthread);
        tg.tg_sig = sig;
        tg.tg_pid = to->p_pid;
        tr_emit(TR_SIGSEND, &tg, sizeof(tg));
}

void
tr_sigdeliver(int sig, uint64_t handler)
{
        struct tr_sig tg;

        if (!tr_wants(curproc, TRC_SIGNAL))
                return;
        memset(&tg, 0, sizeof(tg));
        who(&tg.tg_who, curthread);
        tg.tg_sig = sig;
        tg.tg_handler = handler;
        tr_emit(TR_SIGDELIVER, &tg, sizeof(tg));
}

static int
kt_wanted(const struct kthread *kt)
{
        if (!tr_active || (tr_classes & TRC_SCHED) == 0)
                return 0;
        if (kt->kt_lwp != NULL)
                return tr_wants(kt->kt_lwp->l_proc, TRC_SCHED);
        return (tr_sflags & TRS_ALL) != 0 && (kt->kt_flags & KTF_IDLE) == 0;
}

/* kt made runnable, queued for cpu. Scheduler locks held. */
void
tr_runnable(struct kthread *kt, unsigned int cpu)
{
        struct tr_sched tq;

        if (!kt_wanted(kt))
                return;
        memset(&tq, 0, sizeof(tq));
        who(&tq.tq_who, kt);
        tq.tq_pri = (int16_t)kt->kt_pri;
        tq.tq_cpu = (int16_t)cpu;
        tr_emit(TR_RUNNABLE, &tq, sizeof(tq));
}

/* old off this CPU (for reason), new on. Interrupts off. */
void
tr_switch(struct kthread *old, struct kthread *new, int reason)
{
        struct tr_sched tq;

        if (!tr_active || (tr_classes & TRC_SCHED) == 0)
                return;
        if ((old->kt_flags & KTF_IDLE) == 0 && kt_wanted(old)) {
                memset(&tq, 0, sizeof(tq));
                who(&tq.tq_who, old);
                tq.tq_pri = (int16_t)old->kt_pri;
                tq.tq_reason = (int16_t)reason;
                tr_emit(TR_SWITCHOUT, &tq, sizeof(tq));
        }
        if ((new->kt_flags & KTF_IDLE) != 0) {
                tr_emit(TR_IDLE, NULL, 0);
        } else if (kt_wanted(new)) {
                memset(&tq, 0, sizeof(tq));
                who(&tq.tq_who, new);
                tq.tq_pri = (int16_t)new->kt_pri;
                tr_emit(TR_SWITCHIN, &tq, sizeof(tq));
        }
}

static void
proc_name(char *dst, const struct proc *p)
{
        memset(dst, 0, 16);
        for (int i = 0; i < 15 && p->p_comm[i] != '\0'; i++)
                dst[i] = p->p_comm[i];
}

/* fork: the child a target if the parent is and inherits. */
void
tr_fork(struct proc *parent, struct proc *child)
{
        struct tr_proc tp;

        child->p_trflags = (parent->p_trflags & TRF_INHERIT) != 0 ?
            parent->p_trflags : 0;
        if (!tr_wants(parent, TRC_PROC))
                return;
        memset(&tp, 0, sizeof(tp));
        who(&tp.tp_who, curthread);
        tp.tp_child.tw_pid = child->p_pid;
        if (child->p_lwps != NULL && child->p_lwps->l_kthread != NULL)
                who(&tp.tp_child, child->p_lwps->l_kthread);
        proc_name(tp.tp_name, parent);
        tr_emit(TR_FORK, &tp, sizeof(tp));
}

void
tr_exec(struct proc *p)
{
        struct tr_proc tp;

        if (!tr_wants(p, TRC_PROC))
                return;
        memset(&tp, 0, sizeof(tp));
        who(&tp.tp_who, curthread);
        proc_name(tp.tp_name, p);
        tr_emit(TR_EXEC, &tp, sizeof(tp));
}

void
tr_exit(struct proc *p, int status)
{
        struct tr_proc tp;

        if (!tr_wants(p, TRC_PROC))
                return;
        memset(&tp, 0, sizeof(tp));
        who(&tp.tp_who, curthread);
        tp.tp_status = status;
        proc_name(tp.tp_name, p);
        tr_emit(TR_EXIT, &tp, sizeof(tp));
}

/* A disk transfer starting (done 0) or done, of nsec sectors. */
void
tr_disk(int done, const struct blkdev *bd, uint64_t sector, uint64_t nsec,
    int flags)
{
        struct tr_disk tk;

        if (!tr_wants(curproc, TRC_DISK))
                return;
        memset(&tk, 0, sizeof(tk));
        who(&tk.tk_who, curthread);
        for (int i = 0; i < 15 && bd->bd_name[i] != '\0'; i++)
                tk.tk_dev[i] = bd->bd_name[i];
        tk.tk_flags = (uint32_t)flags;
        tk.tk_bytes = nsec * bd->bd_secsize;
        tk.tk_sector = sector;
        tr_emit(done ? TR_DISKDONE : TR_DISKSTART, &tk, sizeof(tk));
}

/* --- The session. --- */

static void
tr_nop(void *arg __unused)
{
}

static void
tr_untarget_one(struct proc *p, void *arg __unused)
{
        p->p_trflags = 0;
}

/* The session ended: the rings freed once no CPU can be writing them. */
static void
tr_end_locked(void)
{
        if (!tr_active)
                return;
        tr_active = 0;
        mutex_lock(&proctree_lock);
        proc_iterate_locked(tr_untarget_one, NULL);
        mutex_unlock(&proctree_lock);
        smp_call_all(tr_nop, NULL);     /* every writer has left */
        for (unsigned int i = 0; i < tr_nrings; i++) {
                int s = spin_lock(&tr_rings[i].rg_lock);
                uint8_t *buf = tr_rings[i].rg_buf;

                tr_rings[i].rg_buf = NULL;
                spin_unlock(&tr_rings[i].rg_lock, s);
                kmem_free(buf, TR_RINGSIZE);
        }
        tr_nrings = 0;
        vsema(&tr_wake);                /* a reader waiting: no more */
}

static int
tr_start(const struct tr_start *ts, struct cred *cr)
{
        if ((ts->ts_flags & TRS_ALL) != 0 && !CRED_ISROOT(cr))
                return EPERM;
        if (tr_active)
                return EBUSY;
        tr_nrings = ncpus;
        for (unsigned int i = 0; i < tr_nrings; i++) {
                tr_rings[i].rg_buf = kmem_zalloc(TR_RINGSIZE, KM_SLEEP);
                tr_rings[i].rg_head = tr_rings[i].rg_tail = 0;
                tr_rings[i].rg_lost = 0;
        }
        tr_classes = (ts->ts_classes & TRC_ALL) | TRC_PROC;
        tr_sflags = ts->ts_flags & TRS_ALL;
        tr_datalimit = ts->ts_datalimit > TR_DATAMAX ? TR_DATAMAX :
            ts->ts_datalimit;
        tr_reader = curproc->p_pid;
        tr_configured = 0;
        tr_active = 1;
        return 0;
}

/* The superuser, or p's owner while p runs as itself. */
static int
tr_may(const struct proc *p, const struct cred *cr)
{
        const struct cred *pc = p->p_cred;

        if (CRED_ISROOT(cr))
                return 1;
        return (p->p_flags & P_SYSTEM) == 0 && pc->cr_ruid == cr->cr_ruid &&
            pc->cr_uid == pc->cr_ruid && pc->cr_suid == pc->cr_ruid &&
            pc->cr_gid == pc->cr_rgid && pc->cr_sgid == pc->cr_rgid;
}

static int
tr_target(pid_t pid, uint32_t flags, int on, struct cred *cr)
{
        struct proc *p;
        struct tr_proc tp;
        int error = 0;

        if (!tr_active)
                return EINVAL;
        mutex_lock(&proctree_lock);
        if ((p = proc_find_locked(pid)) == NULL || p->p_stat == SZOMB) {
                error = ESRCH;
        } else if (!tr_may(p, cr)) {
                error = EPERM;
        } else if (on) {
                p->p_trflags = TRF_ON |
                    ((flags & TRT_INHERIT) != 0 ? TRF_INHERIT : 0);
                memset(&tp, 0, sizeof(tp));
                tp.tp_who.tw_pid = p->p_pid;
                if (p->p_lwps != NULL && p->p_lwps->l_kthread != NULL)
                        who(&tp.tp_who, p->p_lwps->l_kthread);
                proc_name(tp.tp_name, p);
                tr_emit(TR_NAME, &tp, sizeof(tp));
        } else {
                p->p_trflags = 0;
        }
        mutex_unlock(&proctree_lock);
        return error;
}

int
trace_dev_ioctl(unsigned long cmd, uint64_t arg, struct cred *cr)
{
        struct tr_start ts;
        struct tr_target tt;
        int error, pid;

        switch (cmd) {
        case TRIOC_START:
                if ((error = copyin((const void *)(uintptr_t)arg, &ts,
                    sizeof(ts))) != 0)
                        return error;
                mutex_lock(&tr_lock);
                error = tr_start(&ts, cr);
                mutex_unlock(&tr_lock);
                return error;
        case TRIOC_TARGET:
                if ((error = copyin((const void *)(uintptr_t)arg, &tt,
                    sizeof(tt))) != 0)
                        return error;
                mutex_lock(&tr_lock);
                error = tr_target(tt.tt_pid, tt.tt_flags, 1, cr);
                mutex_unlock(&tr_lock);
                return error;
        case TRIOC_UNTARGET:
                if ((error = copyin((const void *)(uintptr_t)arg, &pid,
                    sizeof(pid))) != 0)
                        return error;
                mutex_lock(&tr_lock);
                error = tr_target(pid, 0, 0, cr);
                mutex_unlock(&tr_lock);
                return error;
        case TRIOC_STOP:
                mutex_lock(&tr_lock);
                tr_end_locked();
                mutex_unlock(&tr_lock);
                return 0;
        default:
                return EINVAL;
        }
}

void
trace_dev_close(void)
{
        mutex_lock(&tr_lock);
        tr_end_locked();
        mutex_unlock(&tr_lock);
}

static int
tr_pending(void)
{
        for (unsigned int i = 0; i < tr_nrings; i++)
                if (tr_rings[i].rg_head != tr_rings[i].rg_tail)
                        return 1;
        return 0;
}

static void
tr_wakeup(void *arg __unused)
{
        vsema(&tr_wake);
}

/*
 * A read: the records waiting (after waiting a tenth of a second for
 * some), each CPU's, whole, then a progress record for each CPU, into a
 * buffer of TR_READMIN bytes or more (EINVAL if less). 0 at
 * the session's end.
 */
int
trace_dev_read(struct uio *uio)
{
        uint8_t *bounce;
        size_t used = 0;
        toid_t id;
        int error = 0;

        /* Room for a whole read, so that nothing drained is lost. */
        if (uio->uio_resid < TR_BOUNCE)
                return EINVAL;
        mutex_lock(&tr_lock);
        if (!tr_active) {
                mutex_unlock(&tr_lock);
                return 0;
        }
        if (!tr_pending()) {
                mutex_unlock(&tr_lock);
                id = timeout(tr_wakeup, NULL, TR_WAIT);
                psema(&tr_wake);
                (void)untimeout(id);
                while (cpsema(&tr_wake))
                        continue;
                mutex_lock(&tr_lock);
                if (!tr_active) {
                        mutex_unlock(&tr_lock);
                        return 0;
                }
        }
        bounce = kmem_alloc(TR_BOUNCE, KM_SLEEP);
        if (!tr_configured) {
                struct tr_rec rec = { TR_CONFIG, 0, 0, 0, gethrtime() };
                struct tr_config tc = { tr_nrings, tr_classes, 1000000000,
                    tr_datalimit, tr_sflags };

                rec.tr_len = (uint16_t)(sizeof(rec) + sizeof(tc));
                memcpy(bounce, &rec, sizeof(rec));
                memcpy(bounce + sizeof(rec), &tc, sizeof(tc));
                used = sizeof(rec) + sizeof(tc);
                tr_configured = 1;
        }
        for (unsigned int i = 0; i < tr_nrings; i++) {
                struct tr_ring *rg = &tr_rings[i];
                struct tr_rec prog;
                int s;

                if (TR_BOUNCE - used < sizeof(prog))
                        break;
                s = spin_lock(&rg->rg_lock);
                while (rg->rg_tail != rg->rg_head) {
                        struct tr_rec rec;

                        for (size_t k = 0; k < sizeof(rec); k++)
                                ((uint8_t *)&rec)[k] = rg->rg_buf[(rg->rg_tail +
                                    k) % TR_RINGSIZE];
                        /* Room for it and the progress record after. */
                        if (TR_BOUNCE - used < rec.tr_len + sizeof(prog))
                                break;
                        for (size_t k = 0; k < rec.tr_len; k++)
                                bounce[used + k] = rg->rg_buf[(rg->rg_tail +
                                    k) % TR_RINGSIZE];
                        rg->rg_tail += rec.tr_len;
                        used += rec.tr_len;
                }
                prog.tr_type = TR_PROGRESS;
                prog.tr_len = sizeof(prog);
                prog.tr_cpu = (uint16_t)i;
                prog.tr_flags = 0;
                /* Before what is still waiting, if a read was cut short. */
                prog.tr_time = rg->rg_tail != rg->rg_head ? 0 : gethrtime();
                spin_unlock(&rg->rg_lock, s);
                if (prog.tr_time != 0) {
                        memcpy(bounce + used, &prog, sizeof(prog));
                        used += sizeof(prog);
                }
        }
        mutex_unlock(&tr_lock);
        error = uiomove(bounce, used, UIO_READ, uio);
        kmem_free(bounce, TR_BOUNCE);
        return error;
}
