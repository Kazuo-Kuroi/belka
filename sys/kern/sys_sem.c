/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * System V semaphores (<sys/sem.h>): semsys (53), with System V's
 * operations SEMCTL, SEMGET and SEMOP, and Belka's SEMTIMEDOP, semop
 * with a relative timeout.
 *
 * semop applies an array of operations all at once or not at all. If
 * one of them cannot be done yet (a decrement past zero, a wait for
 * zero), the caller waits on the set, counted in that semaphore's
 * semncnt or semzcnt, unless that operation says IPC_NOWAIT (EAGAIN).
 * Any change to a set wakes its waiters to try again. A wait ends with
 * EINTR at a signal (System V's semop is not restarted), EIDRM if the
 * set is removed, and EAGAIN when SEMTIMEDOP's time runs out.
 *
 * SEM_UNDO: each process keeps, per semaphore it changed so, the sum of
 * what it would take to undo (semadj); at exit each is applied as far as
 * it can be without going below zero or above SEMVMX. fork does not
 * pass them on; exec keeps them. Setting a value (SETVAL, SETALL) clears
 * every process's for it, and removing a set drops its own.
 *
 * Locking: sem_lock guards everything, and every set's waiters sleep
 * under it.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/ipc.h>
#include <sys/kmem.h>
#include <sys/lwp.h>
#include <sys/proc.h>
#include <sys/sem.h>
#include <sys/synch.h>
#include <sys/sysent.h>
#include <sys/systm.h>

#define SEMMSL          256             /* semaphores in a set */
#define SEMOPM          64              /* operations in one semop */
#define SEMVMX          32767           /* the largest value */

struct sem {
        unsigned short  s_val;
        unsigned short  s_ncnt;         /* waiting for it to rise */
        unsigned short  s_zcnt;         /* waiting for it to be zero */
        pid_t           s_pid;          /* the last to change it */
};

struct semset {
        struct semid_ds ds;
        struct sem      *sems;
        struct sv       sv;             /* waiters, under sem_lock */
        int             inuse;
};

/* One process's semadj for one semaphore (on sem_undos). */
struct semundo {
        struct semundo  *su_next;
        struct proc     *su_proc;
        int             su_id;
        unsigned short  su_num;
        short           su_adj;
};

static struct mutex sem_lock;
static struct semset sem_sets[IPC_SLOTS];       /* sem_lock */
static struct semundo *sem_undos;               /* sem_lock */

void
sem_init(void)
{
        mutex_init(&sem_lock, "sem");
        for (int i = 0; i < IPC_SLOTS; i++)
                sv_init(&sem_sets[i].sv, "semop");
}

static int
sem_id(const struct semset *ss)
{
        return IPC_ID(ss->ds.sem_perm.seq, (int)(ss - sem_sets));
}

/* The set with id, or NULL. sem_lock is held. */
static struct semset *
sem_find(int id)
{
        struct semset *ss;

        if (id < 0)
                return NULL;
        ss = &sem_sets[IPC_SLOT(id)];
        if (!ss->inuse || sem_id(ss) != id)
                return NULL;
        return ss;
}

/*
 * Take off the undo entries for set id (and semaphore num, or all: -1),
 * or (id -1) process p's; the caller frees the list returned. sem_lock
 * is held.
 */
static struct semundo *
sem_undo_take(int id, int num, const struct proc *p)
{
        struct semundo **link = &sem_undos, *su, *out = NULL;

        while ((su = *link) != NULL) {
                if (id >= 0 ? su->su_id == id &&
                    (num < 0 || su->su_num == num) : su->su_proc == p) {
                        *link = su->su_next;
                        su->su_next = out;
                        out = su;
                } else {
                        link = &su->su_next;
                }
        }
        return out;
}

static void
sem_undo_free(struct semundo *list)
{
        struct semundo *su;

        while ((su = list) != NULL) {
                list = su->su_next;
                kmem_free(su, sizeof(*su));
        }
}

/* The caller's entry for (id, num), or NULL. sem_lock is held. */
static struct semundo *
sem_undo_find(const struct proc *p, int id, unsigned int num)
{
        for (struct semundo *su = sem_undos; su != NULL; su = su->su_next)
                if (su->su_proc == p && su->su_id == id && su->su_num == num)
                        return su;
        return NULL;
}

/*
 * Whether the SEM_UNDO operations' adjustments stay within what a short
 * holds (ERANGE otherwise). sem_lock is held.
 */
static int
sem_undo_check(const struct proc *p, int id, const struct sembuf *ops,
    size_t nops)
{
        for (size_t i = 0; i < nops; i++) {
                const struct semundo *su;
                int adj;

                if ((ops[i].sem_flg & SEM_UNDO) == 0 || ops[i].sem_op == 0)
                        continue;
                su = sem_undo_find(p, id, ops[i].sem_num);
                adj = su != NULL ? su->su_adj : 0;
                for (size_t j = 0; j <= i; j++)
                        if ((ops[j].sem_flg & SEM_UNDO) != 0 &&
                            ops[j].sem_num == ops[i].sem_num)
                                adj -= ops[j].sem_op;
                if (adj > SEMVMX || adj < -SEMVMX)
                        return ERANGE;
        }
        return 0;
}

/* The access the low nine bits of a get call's flags ask for. */
static int
sem_wanted(int flags)
{
        return (((flags >> 6) | (flags >> 3) | flags) & 07) << 6;
}

static int
sem_get(key_t key, int nsems, int flags, uint64_t *rv)
{
        struct cred *cr = CRED();
        struct semset *ss = NULL, *free = NULL;
        struct sem *sems;
        int error = 0;

        if (nsems < 0 || nsems > SEMMSL)
                return EINVAL;
        /* Allocated before the lock is taken, in case it is new. */
        sems = nsems > 0 ? kmem_zalloc(sizeof(*sems) * (size_t)nsems,
            KM_SLEEP) : NULL;
        mutex_lock(&sem_lock);
        for (int slot = 0; slot < IPC_SLOTS; slot++) {
                struct semset *s = &sem_sets[slot];

                if (!s->inuse) {
                        if (free == NULL)
                                free = s;
                } else if (key != IPC_PRIVATE && s->ds.sem_perm.key == key) {
                        ss = s;
                        break;
                }
        }
        if (ss != NULL) {
                if ((flags & (IPC_CREAT | IPC_EXCL)) ==
                    (IPC_CREAT | IPC_EXCL))
                        error = EEXIST;
                else if ((error = ipc_access(&ss->ds.sem_perm,
                    sem_wanted(flags), cr)) == 0 && nsems > ss->ds.sem_nsems)
                        error = EINVAL;
                if (error == 0)
                        rv[0] = (uint64_t)sem_id(ss);
        } else if (key != IPC_PRIVATE && (flags & IPC_CREAT) == 0) {
                error = ENOENT;
        } else if (nsems == 0) {
                error = EINVAL;
        } else if (free == NULL) {
                error = ENOSPC;
        } else {
                ss = free;
                ss->inuse = 1;
                ss->sems = sems;
                sems = NULL;
                ss->ds.sem_perm.seq++;
                ipc_perm_init(&ss->ds.sem_perm, key, flags, cr);
                ss->ds.sem_nsems = (unsigned short)nsems;
                ss->ds.sem_otime = 0;
                ss->ds.sem_ctime = ipc_now();
                rv[0] = (uint64_t)sem_id(ss);
        }
        mutex_unlock(&sem_lock);
        if (sems != NULL)
                kmem_free(sems, sizeof(*sems) * (size_t)nsems);
        return error;
}

/*
 * Add adj to the caller's semadj for (id, num), checked already by
 * sem_undo_check. A new entry comes from *spare, allocated before the
 * lock was taken. sem_lock is held.
 */
static void
sem_undo_add(struct proc *p, int id, unsigned short num, int adj,
    struct semundo **spare)
{
        struct semundo *su = sem_undo_find(p, id, num);

        if (su == NULL) {
                su = *spare;
                *spare = NULL;
                su->su_proc = p;
                su->su_id = id;
                su->su_num = num;
                su->su_adj = 0;
                su->su_next = sem_undos;
                sem_undos = su;
        }
        su->su_adj = (short)(su->su_adj + adj);
}

/*
 * Try the operations: 0 if done, or the index of the one that must wait
 * plus one, negated (-(i + 1)); or a positive error. sem_lock is held.
 */
static int
sem_try(struct semset *ss, const struct sembuf *ops, size_t nops)
{
        unsigned short vals[SEMOPM];

        for (size_t i = 0; i < nops; i++) {
                const struct sembuf *op = &ops[i];
                unsigned int v = ss->sems[op->sem_num].s_val;

                /* An earlier operation on the same one counts. */
                for (size_t j = 0; j < i; j++)
                        if (ops[j].sem_num == op->sem_num)
                                v = vals[j];
                if (op->sem_op > 0) {
                        if (v + (unsigned int)op->sem_op > SEMVMX)
                                return ERANGE;
                        v += (unsigned int)op->sem_op;
                } else if (op->sem_op < 0) {
                        if (v < (unsigned int)-op->sem_op)
                                return -(int)(i + 1);
                        v -= (unsigned int)-op->sem_op;
                } else if (v != 0) {
                        return -(int)(i + 1);
                }
                vals[i] = (unsigned short)v;
        }
        for (size_t i = 0; i < nops; i++) {
                ss->sems[ops[i].sem_num].s_val = vals[i];
                ss->sems[ops[i].sem_num].s_pid = curproc->p_pid;
        }
        return 0;
}

static int
sem_op(int id, uint64_t uops, size_t nops, uint64_t utimeout)
{
        struct sembuf ops[SEMOPM];
        struct semundo *spare[SEMOPM];
        struct proc *p = curproc;
        struct lwp *l = curlwp;
        struct semset *ss;
        size_t nundo = 0;
        long ticks = -1;
        int64_t tid = 0;
        int error, alter = 0, timing = 0, r;

        if (nops == 0)
                return EINVAL;
        if (nops > SEMOPM)
                return E2BIG;
        if ((error = copyin((const void *)(uintptr_t)uops, ops,
            nops * sizeof(ops[0]))) != 0)
                return error;
        for (size_t i = 0; i < nops; i++) {
                alter |= ops[i].sem_op != 0;
                if ((ops[i].sem_flg & SEM_UNDO) != 0 && ops[i].sem_op != 0)
                        nundo++;
        }
        for (size_t i = 0; i < nundo; i++)
                spare[i] = kmem_zalloc(sizeof(struct semundo), KM_SLEEP);

        mutex_lock(&sem_lock);
        if ((ss = sem_find(id)) == NULL) {
                error = EINVAL;
                goto out;
        }
        for (size_t i = 0; i < nops; i++) {
                if (ops[i].sem_num >= ss->ds.sem_nsems) {
                        error = EFBIG;
                        goto out;
                }
        }
        if ((error = ipc_access(&ss->ds.sem_perm, alter ? 0200 : 0400,
            CRED())) != 0)
                goto out;
        for (;;) {
                struct sem *s;
                const struct sembuf *op;

                if ((error = sem_undo_check(p, id, ops, nops)) != 0)
                        break;
                if ((r = sem_try(ss, ops, nops)) >= 0) {
                        error = r;
                        break;
                }
                op = &ops[-r - 1];
                if ((op->sem_flg & IPC_NOWAIT) != 0) {
                        error = EAGAIN;
                        break;
                }
                if (!timing) {
                        if (utimeout != 0 && (error = lwp_timeout_ticks(
                            utimeout, &ticks)) != 0)
                                break;
                        if (ticks == 0) {
                                error = EAGAIN;
                                break;
                        }
                        if (ticks > 0)
                                tid = lwp_timeout_start(ticks);
                        timing = 1;
                }
                if (l->l_timedout) {
                        error = EAGAIN;
                        break;
                }
                s = &ss->sems[op->sem_num];
                if (op->sem_op < 0)
                        s->s_ncnt++;
                else
                        s->s_zcnt++;
                r = sv_wait_mutex_sig(&ss->sv, &sem_lock);
                mutex_lock(&sem_lock);
                if (sem_find(id) != ss) {
                        error = EIDRM;          /* its counts went with it */
                        break;
                }
                if (op->sem_op < 0)
                        s->s_ncnt--;
                else
                        s->s_zcnt--;
                if (r != 0 && !l->l_timedout && sig_sleep_check() != 0) {
                        error = EINTR;
                        break;
                }
        }
        if (error == 0) {
                for (size_t i = 0, k = 0; i < nops; i++) {
                        if ((ops[i].sem_flg & SEM_UNDO) == 0 ||
                            ops[i].sem_op == 0)
                                continue;
                        sem_undo_add(p, id, ops[i].sem_num, -ops[i].sem_op,
                            &spare[k++]);
                }
        }
        if (error == 0) {
                ss->ds.sem_otime = ipc_now();
                if (alter)
                        sv_broadcast(&ss->sv);
        }
out:
        mutex_unlock(&sem_lock);
        if (timing && ticks > 0)
                lwp_timeout_stop(tid);
        for (size_t i = 0; i < nundo; i++)
                if (spare[i] != NULL)
                        kmem_free(spare[i], sizeof(struct semundo));
        return error;
}

static int
sem_ctl(int id, int num, int cmd, uint64_t arg, uint64_t *rv)
{
        struct cred *cr = CRED();
        struct semundo *dead = NULL;
        struct semid_ds ds;
        unsigned short *vals = NULL;
        struct semset *ss;
        size_t nvals = 0;
        int error = 0;

        if (cmd == IPC_SET && (error = copyin((const void *)(uintptr_t)arg,
            &ds, sizeof(ds))) != 0)
                return error;
        if (cmd == GETALL || cmd == SETALL) {
                /* The set's size may change; SEMMSL is enough for any. */
                nvals = SEMMSL;
                vals = kmem_alloc(nvals * sizeof(*vals), KM_SLEEP);
        }
        mutex_lock(&sem_lock);
        if ((ss = sem_find(id)) == NULL) {
                error = EINVAL;
                goto out;
        }
        if ((cmd == GETNCNT || cmd == GETPID || cmd == GETVAL ||
            cmd == GETZCNT || cmd == SETVAL) &&
            (num < 0 || num >= ss->ds.sem_nsems)) {
                error = EINVAL;
                goto out;
        }
        switch (cmd) {
        case IPC_STAT:
                if ((error = ipc_access(&ss->ds.sem_perm, 0400, cr)) == 0)
                        ds = ss->ds;
                break;
        case IPC_SET:
                if ((error = ipc_perm_set(&ss->ds.sem_perm, &ds.sem_perm,
                    cr)) == 0)
                        ss->ds.sem_ctime = ipc_now();
                break;
        case IPC_RMID:
                if (!ipc_owner(&ss->ds.sem_perm, cr)) {
                        error = EPERM;
                        break;
                }
                dead = sem_undo_take(id, -1, NULL);
                kmem_free(ss->sems, sizeof(*ss->sems) * ss->ds.sem_nsems);
                ss->sems = NULL;
                ss->inuse = 0;
                ss->ds.sem_perm.key = IPC_PRIVATE;
                sv_broadcast(&ss->sv);
                break;
        case GETNCNT:
        case GETPID:
        case GETVAL:
        case GETZCNT:
                if ((error = ipc_access(&ss->ds.sem_perm, 0400, cr)) != 0)
                        break;
                rv[0] = cmd == GETNCNT ? ss->sems[num].s_ncnt :
                    cmd == GETPID ? (uint64_t)ss->sems[num].s_pid :
                    cmd == GETVAL ? ss->sems[num].s_val :
                    ss->sems[num].s_zcnt;
                break;
        case GETALL:
                if ((error = ipc_access(&ss->ds.sem_perm, 0400, cr)) != 0)
                        break;
                nvals = ss->ds.sem_nsems;
                for (size_t i = 0; i < nvals; i++)
                        vals[i] = ss->sems[i].s_val;
                break;
        case SETVAL:
                if ((error = ipc_access(&ss->ds.sem_perm, 0200, cr)) != 0)
                        break;
                if ((int)arg < 0 || (int)arg > SEMVMX) {
                        error = ERANGE;
                        break;
                }
                ss->sems[num].s_val = (unsigned short)(int)arg;
                ss->sems[num].s_pid = curproc->p_pid;
                dead = sem_undo_take(id, num, NULL);
                ss->ds.sem_ctime = ipc_now();
                sv_broadcast(&ss->sv);
                break;
        case SETALL:
                if ((error = ipc_access(&ss->ds.sem_perm, 0200, cr)) != 0)
                        break;
                nvals = ss->ds.sem_nsems;
                mutex_unlock(&sem_lock);
                error = copyin((const void *)(uintptr_t)arg, vals,
                    nvals * sizeof(*vals));
                mutex_lock(&sem_lock);
                if (error == 0 && (sem_find(id) != ss ||
                    ss->ds.sem_nsems != nvals))
                        error = EIDRM;
                for (size_t i = 0; error == 0 && i < nvals; i++)
                        if (vals[i] > SEMVMX)
                                error = ERANGE;
                if (error != 0)
                        break;
                for (size_t i = 0; i < nvals; i++) {
                        ss->sems[i].s_val = vals[i];
                        ss->sems[i].s_pid = curproc->p_pid;
                }
                dead = sem_undo_take(id, -1, NULL);
                ss->ds.sem_ctime = ipc_now();
                sv_broadcast(&ss->sv);
                break;
        default:
                error = EINVAL;
                break;
        }
out:
        mutex_unlock(&sem_lock);
        if (error == 0 && cmd == IPC_STAT)
                error = copyout(&ds, (void *)(uintptr_t)arg, sizeof(ds));
        if (error == 0 && cmd == GETALL)
                error = copyout(vals, (void *)(uintptr_t)arg,
                    nvals * sizeof(*vals));
        if (vals != NULL)
                kmem_free(vals, SEMMSL * sizeof(*vals));
        sem_undo_free(dead);
        return error;
}

/*
 * A process exits: its semadj applied, each as far as it goes between
 * zero and SEMVMX, and its entries freed.
 */
void
sem_exit(struct proc *p)
{
        struct semundo *su, *list;

        mutex_lock(&sem_lock);
        list = sem_undo_take(-1, -1, p);
        for (su = list; su != NULL; su = su->su_next) {
                struct semset *ss = sem_find(su->su_id);
                int v;

                if (ss == NULL || su->su_num >= ss->ds.sem_nsems)
                        continue;
                v = ss->sems[su->su_num].s_val + su->su_adj;
                ss->sems[su->su_num].s_val = (unsigned short)(v < 0 ? 0 :
                    v > SEMVMX ? SEMVMX : v);
                ss->sems[su->su_num].s_pid = p->p_pid;
                sv_broadcast(&ss->sv);
        }
        mutex_unlock(&sem_lock);
        sem_undo_free(list);
}

/* SEMIDS: the sets' ids, as ipcs lists them. */
static int
sem_ids(uint64_t ubuf, unsigned int nbuf, uint64_t un)
{
        int ids[IPC_SLOTS];
        unsigned int n = 0;

        mutex_lock(&sem_lock);
        for (int slot = 0; slot < IPC_SLOTS; slot++)
                if (sem_sets[slot].inuse)
                        ids[n++] = sem_id(&sem_sets[slot]);
        mutex_unlock(&sem_lock);
        return ipc_ids_out(ids, n, ubuf, nbuf, un);
}

/* semsys(op, ...): System V's semaphore calls. */
int
sys_semsys(const uint64_t *args, uint64_t *rv)
{
        switch ((int)args[0]) {
        case SEMCTL:
                return sem_ctl((int)args[1], (int)args[2], (int)args[3],
                    args[4], rv);
        case SEMGET:
                return sem_get((key_t)args[1], (int)args[2], (int)args[3], rv);
        case SEMOP:
                return sem_op((int)args[1], args[2], (size_t)args[3], 0);
        case SEMTIMEDOP:
                return sem_op((int)args[1], args[2], (size_t)args[3], args[4]);
        case SEMIDS:
                return sem_ids(args[1], (unsigned int)args[2], args[3]);
        default:
                return EINVAL;
        }
}
