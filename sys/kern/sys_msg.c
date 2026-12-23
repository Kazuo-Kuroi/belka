/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * System V message queues (<sys/msg.h>): msgsys (49), with System V's
 * operations MSGGET, MSGCTL, MSGRCV and MSGSND.
 *
 * A message is a type (a long, at least 1) and up to MSGMAX bytes, as
 * the caller's buffer has them: the type, then the bytes. A queue holds
 * at most msg_qbytes bytes (MSGMNB to begin with; only root may raise
 * it past that) and as many messages; a sender waits for room, and a
 * receiver for a message of the type it asks (0: any; above 0: that
 * one; below 0: the lowest type up to its magnitude), unless it says
 * IPC_NOWAIT (EAGAIN, ENOMSG). A message longer than the receiver's
 * buffer stays queued (E2BIG), or with MSG_NOERROR is cut short. A wait
 * ends with EINTR at a signal and EIDRM if the queue is removed.
 *
 * Locking: msg_lock guards everything; senders and receivers sleep
 * under it.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/ipc.h>
#include <sys/kmem.h>
#include <sys/msg.h>
#include <sys/proc.h>
#include <sys/synch.h>
#include <sys/sysent.h>
#include <sys/systm.h>

#define MSGMAX          65536           /* bytes in a message */
#define MSGMNB          65536           /* bytes in a queue, at first */

struct kmsg {
        struct kmsg     *km_next;
        long            km_type;
        size_t          km_len;
        unsigned char   km_data[];
};

struct msgq {
        struct msqid_ds ds;
        struct kmsg     *msgs;          /* oldest first */
        struct kmsg     **tail;
        struct sv       rsv;            /* receivers wait for a message */
        struct sv       wsv;            /* senders wait for room */
        int             inuse;
};

static struct mutex msg_lock;
static struct msgq msg_queues[IPC_SLOTS];       /* msg_lock */

void
msg_init(void)
{
        mutex_init(&msg_lock, "msg");
        for (int i = 0; i < IPC_SLOTS; i++) {
                sv_init(&msg_queues[i].rsv, "msgrcv");
                sv_init(&msg_queues[i].wsv, "msgsnd");
        }
}

static int
msg_id(const struct msgq *mq)
{
        return IPC_ID(mq->ds.msg_perm.seq, (int)(mq - msg_queues));
}

/* The queue with id, or NULL. msg_lock is held. */
static struct msgq *
msg_find(int id)
{
        struct msgq *mq;

        if (id < 0)
                return NULL;
        mq = &msg_queues[IPC_SLOT(id)];
        if (!mq->inuse || msg_id(mq) != id)
                return NULL;
        return mq;
}

static void
msg_free(struct kmsg *m)
{
        kmem_free(m, sizeof(*m) + m->km_len);
}

/*
 * Sleep on sv under msg_lock until woken: 0, or EINTR at a signal, or
 * EIDRM if the queue (id) went meanwhile.
 */
static int
msg_sleep(struct sv *sv, int id)
{
        int r = sv_wait_mutex_sig(sv, &msg_lock);

        mutex_lock(&msg_lock);
        if (msg_find(id) == NULL)
                return EIDRM;
        if (r != 0 && sig_sleep_check() != 0)
                return EINTR;
        return 0;
}

/* The access the low nine bits of a get call's flags ask for. */
static int
msg_wanted(int flags)
{
        return (((flags >> 6) | (flags >> 3) | flags) & 07) << 6;
}

static int
msg_get(key_t key, int flags, uint64_t *rv)
{
        struct cred *cr = CRED();
        struct msgq *mq = NULL, *free = NULL;
        int error = 0;

        mutex_lock(&msg_lock);
        for (int slot = 0; slot < IPC_SLOTS; slot++) {
                struct msgq *q = &msg_queues[slot];

                if (!q->inuse) {
                        if (free == NULL)
                                free = q;
                } else if (key != IPC_PRIVATE && q->ds.msg_perm.key == key) {
                        mq = q;
                        break;
                }
        }
        if (mq != NULL) {
                if ((flags & (IPC_CREAT | IPC_EXCL)) ==
                    (IPC_CREAT | IPC_EXCL))
                        error = EEXIST;
                else
                        error = ipc_access(&mq->ds.msg_perm, msg_wanted(flags),
                            cr);
                if (error == 0)
                        rv[0] = (uint64_t)msg_id(mq);
        } else if (key != IPC_PRIVATE && (flags & IPC_CREAT) == 0) {
                error = ENOENT;
        } else if (free == NULL) {
                error = ENOSPC;
        } else {
                mq = free;
                mq->inuse = 1;
                mq->msgs = NULL;
                mq->tail = &mq->msgs;
                mq->ds.msg_perm.seq++;
                ipc_perm_init(&mq->ds.msg_perm, key, flags, cr);
                mq->ds.msg_qnum = 0;
                mq->ds.msg_qbytes = MSGMNB;
                mq->ds.msg_cbytes = 0;
                mq->ds.msg_lspid = mq->ds.msg_lrpid = 0;
                mq->ds.msg_stime = mq->ds.msg_rtime = 0;
                mq->ds.msg_ctime = ipc_now();
                rv[0] = (uint64_t)msg_id(mq);
        }
        mutex_unlock(&msg_lock);
        return error;
}

static int
msg_snd(int id, uint64_t umsg, size_t size, int flags)
{
        struct kmsg *m;
        struct msgq *mq;
        long type;
        int error;

        if (size > MSGMAX)
                return EINVAL;
        if ((error = copyin((const void *)(uintptr_t)umsg, &type,
            sizeof(type))) != 0)
                return error;
        if (type < 1)
                return EINVAL;
        m = kmem_alloc(sizeof(*m) + size, KM_SLEEP);
        m->km_next = NULL;
        m->km_type = type;
        m->km_len = size;
        if ((error = copyin((const void *)(uintptr_t)(umsg + sizeof(long)),
            m->km_data, size)) != 0) {
                msg_free(m);
                return error;
        }
        mutex_lock(&msg_lock);
        if ((mq = msg_find(id)) == NULL) {
                error = EINVAL;
                goto out;
        }
        if ((error = ipc_access(&mq->ds.msg_perm, 0200, CRED())) != 0)
                goto out;
        /* Room for its bytes, and for one more message (as many as bytes). */
        while (mq->ds.msg_cbytes + size > mq->ds.msg_qbytes ||
            mq->ds.msg_qnum + 1 > mq->ds.msg_qbytes) {
                if ((flags & IPC_NOWAIT) != 0) {
                        error = EAGAIN;
                        goto out;
                }
                if ((error = msg_sleep(&mq->wsv, id)) != 0)
                        goto out;
        }
        *mq->tail = m;
        mq->tail = &m->km_next;
        m = NULL;
        mq->ds.msg_qnum++;
        mq->ds.msg_cbytes += size;
        mq->ds.msg_lspid = curproc->p_pid;
        mq->ds.msg_stime = ipc_now();
        sv_broadcast(&mq->rsv);
out:
        mutex_unlock(&msg_lock);
        if (m != NULL)
                msg_free(m);
        return error;
}

/* The message msgrcv asked for, by the link to it, or NULL. */
static struct kmsg **
msg_pick(struct msgq *mq, long type)
{
        struct kmsg **link, **best = NULL;

        for (link = &mq->msgs; *link != NULL; link = &(*link)->km_next) {
                long t = (*link)->km_type;

                if (type == 0 || t == type)
                        return link;
                if (type < 0 && t <= -type &&
                    (best == NULL || t < (*best)->km_type))
                        best = link;
        }
        return best;
}

static int
msg_rcv(int id, uint64_t umsg, size_t size, long type, int flags,
    uint64_t *rv)
{
        struct kmsg **link, *m = NULL;
        struct msgq *mq;
        size_t len;
        int error;

        if ((ssize_t)size < 0)
                return EINVAL;
        mutex_lock(&msg_lock);
        if ((mq = msg_find(id)) == NULL) {
                error = EINVAL;
                goto out;
        }
        if ((error = ipc_access(&mq->ds.msg_perm, 0400, CRED())) != 0)
                goto out;
        while ((link = msg_pick(mq, type)) == NULL) {
                if ((flags & IPC_NOWAIT) != 0) {
                        error = ENOMSG;
                        goto out;
                }
                if ((error = msg_sleep(&mq->rsv, id)) != 0)
                        goto out;
        }
        if ((*link)->km_len > size && (flags & MSG_NOERROR) == 0) {
                error = E2BIG;
                goto out;
        }
        m = *link;
        *link = m->km_next;
        if (mq->tail == &m->km_next)
                mq->tail = link;
        mq->ds.msg_qnum--;
        mq->ds.msg_cbytes -= m->km_len;
        mq->ds.msg_lrpid = curproc->p_pid;
        mq->ds.msg_rtime = ipc_now();
        sv_broadcast(&mq->wsv);
out:
        mutex_unlock(&msg_lock);
        if (m == NULL)
                return error;
        len = m->km_len < size ? m->km_len : size;
        if ((error = copyout(&m->km_type, (void *)(uintptr_t)umsg,
            sizeof(long))) == 0)
                error = copyout(m->km_data,
                    (void *)(uintptr_t)(umsg + sizeof(long)), len);
        msg_free(m);
        if (error == 0)
                rv[0] = len;
        return error;
}

static int
msg_ctl(int id, int cmd, uint64_t ubuf)
{
        struct cred *cr = CRED();
        struct kmsg *dead = NULL;
        struct msqid_ds ds;
        struct msgq *mq;
        int error = 0;

        if (cmd == IPC_SET && (error = copyin((const void *)(uintptr_t)ubuf,
            &ds, sizeof(ds))) != 0)
                return error;
        mutex_lock(&msg_lock);
        if ((mq = msg_find(id)) == NULL) {
                mutex_unlock(&msg_lock);
                return EINVAL;
        }
        switch (cmd) {
        case IPC_STAT:
                if ((error = ipc_access(&mq->ds.msg_perm, 0400, cr)) == 0)
                        ds = mq->ds;
                break;
        case IPC_SET:
                if (!ipc_owner(&mq->ds.msg_perm, cr)) {
                        error = EPERM;
                        break;
                }
                if (ds.msg_qbytes > mq->ds.msg_qbytes && !CRED_ISROOT(cr) &&
                    ds.msg_qbytes > MSGMNB) {
                        error = EPERM;
                        break;
                }
                (void)ipc_perm_set(&mq->ds.msg_perm, &ds.msg_perm, cr);
                mq->ds.msg_qbytes = ds.msg_qbytes;
                mq->ds.msg_ctime = ipc_now();
                sv_broadcast(&mq->wsv);
                break;
        case IPC_RMID:
                if (!ipc_owner(&mq->ds.msg_perm, cr)) {
                        error = EPERM;
                        break;
                }
                dead = mq->msgs;
                mq->msgs = NULL;
                mq->inuse = 0;
                mq->ds.msg_perm.key = IPC_PRIVATE;
                sv_broadcast(&mq->rsv);
                sv_broadcast(&mq->wsv);
                break;
        default:
                error = EINVAL;
                break;
        }
        mutex_unlock(&msg_lock);
        while (dead != NULL) {
                struct kmsg *m = dead;

                dead = m->km_next;
                msg_free(m);
        }
        if (error == 0 && cmd == IPC_STAT)
                error = copyout(&ds, (void *)(uintptr_t)ubuf, sizeof(ds));
        return error;
}

/* MSGIDS: the queues' ids, as ipcs lists them. */
static int
msg_ids(uint64_t ubuf, unsigned int nbuf, uint64_t un)
{
        int ids[IPC_SLOTS];
        unsigned int n = 0;

        mutex_lock(&msg_lock);
        for (int slot = 0; slot < IPC_SLOTS; slot++)
                if (msg_queues[slot].inuse)
                        ids[n++] = msg_id(&msg_queues[slot]);
        mutex_unlock(&msg_lock);
        return ipc_ids_out(ids, n, ubuf, nbuf, un);
}

/* msgsys(op, ...): System V's message queue calls. */
int
sys_msgsys(const uint64_t *args, uint64_t *rv)
{
        switch ((int)args[0]) {
        case MSGGET:
                return msg_get((key_t)args[1], (int)args[2], rv);
        case MSGCTL:
                return msg_ctl((int)args[1], (int)args[2], args[3]);
        case MSGRCV:
                return msg_rcv((int)args[1], args[2], (size_t)args[3],
                    (long)args[4], (int)args[5], rv);
        case MSGSND:
                return msg_snd((int)args[1], args[2], (size_t)args[3],
                    (int)args[4]);
        case MSGIDS:
                return msg_ids(args[1], (unsigned int)args[2], args[3]);
        default:
                return EINVAL;
        }
}
