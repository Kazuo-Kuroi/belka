/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * POSIX message queues (<sys/mqueue.h>): mq_open, mq_unlink,
 * mq_timedsend, mq_timedreceive, mq_notify and mq_getsetattr.
 *
 * A queue is a vnode of its own, as an epoll instance is, and a queue
 * descriptor is a file descriptor opening it: poll and epoll see it
 * readable while it holds a message and writable while it has room.
 * Names are a flat table of their own, not a file system: one name, of
 * up to MQ_NAME_MAX bytes and no '/', for each queue. The table holds a
 * reference to each named queue until mq_unlink; a queue unlinked while
 * open lives on, nameless, until its last close.
 *
 * Messages are kept highest priority first, and in the order they were
 * sent within a priority. Each is allocated when it is sent: a queue
 * costs only what it holds. A queue's limits are fixed when it is made,
 * within MQ_MAX_MAXMSG and MQ_MAX_MSGSIZE, and at most MQ_MAX_QUEUES are
 * named at once.
 *
 * Opening checks the queue's mode against the caller, as a file's is;
 * only its owner or root may unlink it. mq_open's descriptors are always
 * closed on exec, as POSIX says they are.
 *
 * Notification (mq_notify): one process at a time may register to be
 * told when a message reaches the queue while it is empty and nobody is
 * waiting in mq_receive. It is told once (SIGEV_SIGNAL: the signal, with
 * si_code SI_MESGQ and its value; SIGEV_NONE: nothing) and the
 * registration is removed. The registration names the process by its
 * handle (kern/sys_pidfd.c), never by its id: it lapses when the process
 * exits, and is removed when the process closes a descriptor for the
 * queue whose close is the last. libc makes SIGEV_THREAD of SIGEV_SIGNAL
 * and a thread of its own, or refuses it.
 *
 * Locking (doc/design/lock-order.md):
 *   mq_names_lock  the name table, every queue's mq_name and mq_named.
 *   mq_mtx         one queue's messages, waiters and registration.
 * Neither is held while a notification is sent (proctree_lock) or while
 * user memory is copied.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/kmem.h>
#include <sys/lwp.h>
#include <sys/mqueue.h>
#include <sys/param.h>
#include <sys/poll.h>
#include <sys/proc.h>
#include <sys/signal.h>
#include <sys/specvn.h>
#include <sys/synch.h>
#include <sys/sysent.h>
#include <sys/systm.h>
#include <sys/vnode.h>

struct mqmsg {
        struct mqmsg    *mm_next;
        size_t          mm_len;
        unsigned int    mm_prio;
        unsigned char   mm_data[];
};

struct mqueue {
        struct specattr mq_sattr;       /* first: the spec operations' v_data */
        struct vnode    mq_vnode;
        struct mutex    mq_mtx;
        struct sv       mq_rsv;         /* receivers wait for a message */
        struct sv       mq_wsv;         /* senders wait for room */
        struct pollhead mq_ph;
        struct mqmsg    *mq_msgs;       /* highest priority first, mq_mtx */
        long            mq_maxmsg;
        long            mq_msgsize;
        long            mq_curmsgs;     /* mq_mtx */
        int             mq_nrecv;       /* receivers waiting, mq_mtx */
        struct prochandle *mq_nproc;    /* registered, or NULL, mq_mtx */
        int             mq_nhow;        /* MQN_NONE or MQN_SIGNAL */
        int             mq_nsigno;
        union sigval    mq_nvalue;
        struct mqueue   *mq_next;       /* in the table, mq_names_lock */
        char            *mq_name;       /* kmem, mq_namelen + 1 bytes */
        size_t          mq_namelen;
        int             mq_named;       /* in the table, mq_names_lock */
};

static struct mutex mq_names_lock;
static struct mqueue *mq_names;         /* mq_names_lock */
static int mq_nnamed;                   /* mq_names_lock */

static const struct vnodeops mq_ops;

void
mqueue_init(void)
{
        mutex_init(&mq_names_lock, "mq names");
}

/* The queue behind a file, or NULL if it is not one. */
static struct mqueue *
mq_of(struct file *fp)
{
        return fp->f_vnode->v_op == &mq_ops ? fp->f_vnode->v_data : NULL;
}

/*
 * Copy in a queue's name: one leading '/' is dropped; the rest must be
 * non-empty and have no '/'. buf holds MQ_NAME_MAX + 2 bytes.
 */
static int
mq_name_in(uint64_t uname, char *buf, size_t *lenp)
{
        size_t len, i;
        int error;

        error = copyinstr((const char *)(uintptr_t)uname, buf,
            MQ_NAME_MAX + 2, &len);
        if (error == ENAMETOOLONG)
                return ENAMETOOLONG;
        if (error != 0)
                return error;
        len--;                          /* without the NUL */
        if (len > 0 && buf[0] == '/') {
                memmove(buf, buf + 1, len);
                len--;
        }
        if (len == 0)
                return EINVAL;
        if (len > MQ_NAME_MAX)
                return ENAMETOOLONG;
        for (i = 0; i < len; i++)
                if (buf[i] == '/')
                        return EINVAL;
        *lenp = len;
        return 0;
}

/* The named queue, or NULL. mq_names_lock is held. */
static struct mqueue *
mq_lookup(const char *name, size_t len)
{
        for (struct mqueue *mq = mq_names; mq != NULL; mq = mq->mq_next)
                if (mq->mq_namelen == len && memcmp(mq->mq_name, name, len) == 0)
                        return mq;
        return NULL;
}

/* Whether the registration is still someone's. mq_mtx is held. */
static int
mq_registered(struct mqueue *mq)
{
        return mq->mq_nproc != NULL && !proc_handle_exited(mq->mq_nproc);
}

/*
 * Take the registration off the queue, for the caller to send (if
 * notify) and let go of. mq_mtx is held.
 */
static struct prochandle *
mq_unregister(struct mqueue *mq)
{
        struct prochandle *hd = mq->mq_nproc;

        mq->mq_nproc = NULL;
        return hd;
}

/* The last close of a file: its process's registration, if any, goes. */
static int
mq_close(struct vnode *vp, int flags __unused, struct cred *cr __unused)
{
        struct mqueue *mq = vp->v_data;
        struct prochandle *own, *hd = NULL;

        own = __atomic_load_n(&curproc->p_handle, __ATOMIC_ACQUIRE);
        mutex_lock(&mq->mq_mtx);
        if (own != NULL && mq->mq_nproc == own)
                hd = mq_unregister(mq);
        mutex_unlock(&mq->mq_mtx);
        if (hd != NULL)
                proc_handle_rele(hd);
        return 0;
}

static int
mq_rw(struct vnode *vp __unused, struct uio *uio __unused, int flags __unused,
    struct cred *cr __unused)
{
        return EINVAL;
}

static int
mq_poll(struct vnode *vp, short events, short *reventsp,
    struct pollhead **phpp, struct cred *cr __unused)
{
        struct mqueue *mq = vp->v_data;
        short rev = 0;

        mutex_lock(&mq->mq_mtx);
        if (mq->mq_curmsgs > 0)
                rev |= POLLIN | POLLRDNORM;
        if (mq->mq_curmsgs < mq->mq_maxmsg)
                rev |= POLLOUT | POLLWRNORM;
        mutex_unlock(&mq->mq_mtx);
        *reventsp = rev & events;
        *phpp = &mq->mq_ph;
        return 0;
}

/* The last reference: unnamed and unopened, the queue goes. */
static int
mq_inactive(struct vnode *vp, struct cred *cr __unused)
{
        struct mqueue *mq = vp->v_data;
        struct mqmsg *m;

        while ((m = mq->mq_msgs) != NULL) {
                mq->mq_msgs = m->mm_next;
                kmem_free(m, sizeof(*m) + m->mm_len);
        }
        if (mq->mq_nproc != NULL)
                proc_handle_rele(mq->mq_nproc);
        kmem_free(mq->mq_name, mq->mq_namelen + 1);
        vn_destroy(vp);
        kmem_free(mq, sizeof(*mq));
        return 0;
}

static const struct vnodeops mq_ops = {
        NULL, mq_close, mq_rw, mq_rw, spec_getattr, spec_setattr,
        spec_access, spec_lookup, spec_create, spec_name1, spec_link,
        spec_rename, spec_mkdir, spec_name1, spec_readdir, spec_symlink,
        spec_readlink, spec_fsync, mq_inactive, spec_putpage, spec_reclaim,
        spec_getpage, mq_poll, NULL, NULL, NULL
};

/* A new queue, unnamed and unreferenced. */
static struct mqueue *
mq_alloc(const char *name, size_t len, mode_t mode, long maxmsg, long msgsize)
{
        struct mqueue *mq = kmem_zalloc(sizeof(*mq), KM_SLEEP);

        mutex_init(&mq->mq_mtx, "mqueue");
        sv_init(&mq->mq_rsv, "mq recv");
        sv_init(&mq->mq_wsv, "mq send");
        pollhead_init(&mq->mq_ph);
        mq->mq_maxmsg = maxmsg;
        mq->mq_msgsize = msgsize;
        mq->mq_name = kmem_alloc(len + 1, KM_SLEEP);
        memcpy(mq->mq_name, name, len);
        mq->mq_name[len] = '\0';
        mq->mq_namelen = len;
        specattr_init(&mq->mq_sattr, mode, CRED()->cr_uid, CRED()->cr_gid, 0);
        vn_init(&mq->mq_vnode, NULL, VNON, &mq_ops, mq);
        return mq;
}

/*
 * mq_open(name, oflag, mode, attr): a descriptor for the named queue,
 * made with O_CREAT if there is none (attr NULL: the default limits).
 */
int
sys_mq_open(const uint64_t *args, uint64_t *rv)
{
        int oflag = (int)args[1], fflag, access, fd, error;
        mode_t mode = (mode_t)args[2] & 07777;
        long maxmsg = MQ_DEF_MAXMSG, msgsize = MQ_DEF_MSGSIZE;
        char name[MQ_NAME_MAX + 2];
        struct mqueue *mq;
        struct mq_attr a;
        struct file *fp;
        size_t len;

        if ((oflag & ~(O_ACCMODE | O_CREAT | O_EXCL | O_NONBLOCK |
            O_CLOEXEC)) != 0)
                return EINVAL;
        switch (oflag & O_ACCMODE) {
        case O_RDONLY:
                fflag = FREAD;
                access = VREAD;
                break;
        case O_WRONLY:
                fflag = FWRITE;
                access = VWRITE;
                break;
        case O_RDWR:
                fflag = FREAD | FWRITE;
                access = VREAD | VWRITE;
                break;
        default:
                return EINVAL;
        }
        if ((error = mq_name_in(args[0], name, &len)) != 0)
                return error;
        if ((oflag & O_CREAT) != 0 && args[3] != 0) {
                if ((error = copyin((const void *)(uintptr_t)args[3], &a,
                    sizeof(a))) != 0)
                        return error;
                if (a.mq_maxmsg <= 0 || a.mq_maxmsg > MQ_MAX_MAXMSG ||
                    a.mq_msgsize <= 0 || a.mq_msgsize > MQ_MAX_MSGSIZE)
                        return EINVAL;
                maxmsg = a.mq_maxmsg;
                msgsize = a.mq_msgsize;
        }

        mutex_lock(&mq_names_lock);
        if ((mq = mq_lookup(name, len)) != NULL) {
                if ((oflag & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
                        error = EEXIST;
                else
                        error = vaccess(VNON, mq->mq_sattr.sa_mode,
                            mq->mq_sattr.sa_uid, mq->mq_sattr.sa_gid,
                            access, CRED());
                if (error == 0)
                        VN_HOLD(&mq->mq_vnode);         /* the file's */
        } else if ((oflag & O_CREAT) == 0) {
                error = ENOENT;
        } else if (mq_nnamed >= MQ_MAX_QUEUES) {
                error = ENOSPC;
        } else {
                mq = mq_alloc(name, len, mode & ~curproc->p_cmask & 0777,
                    maxmsg, msgsize);
                mq->mq_named = 1;
                mq->mq_next = mq_names;
                mq_names = mq;
                mq_nnamed++;
                VN_HOLD(&mq->mq_vnode);         /* the table's */
                VN_HOLD(&mq->mq_vnode);         /* the file's */
        }
        mutex_unlock(&mq_names_lock);
        if (error != 0)
                return error;

        fp = falloc(&mq->mq_vnode,
            fflag | ((oflag & O_NONBLOCK) != 0 ? FNONBLOCK : 0));
        if ((error = fd_alloc_flags(curproc, fp, 0, FD_CLOEXEC, &fd)) != 0) {
                frele(fp);
                return error;
        }
        rv[0] = (uint64_t)fd;
        return 0;
}

/* mq_unlink(name): the name goes; the queue, at its last close. */
int
sys_mq_unlink(const uint64_t *args, uint64_t *rv __unused)
{
        char name[MQ_NAME_MAX + 2];
        struct mqueue *mq, **link;
        struct cred *cr = CRED();
        size_t len;
        int error;

        if ((error = mq_name_in(args[0], name, &len)) != 0)
                return error;
        mutex_lock(&mq_names_lock);
        if ((mq = mq_lookup(name, len)) == NULL) {
                mutex_unlock(&mq_names_lock);
                return ENOENT;
        }
        if (!CRED_ISROOT(cr) && cr->cr_uid != mq->mq_sattr.sa_uid) {
                mutex_unlock(&mq_names_lock);
                return EACCES;
        }
        for (link = &mq_names; *link != mq; link = &(*link)->mq_next)
                continue;
        *link = mq->mq_next;
        mq->mq_next = NULL;
        mq->mq_named = 0;
        mq_nnamed--;
        mutex_unlock(&mq_names_lock);
        VN_RELE(&mq->mq_vnode);                 /* the table's */
        return 0;
}

/* The queue a call names, held, opened for fflag; or EBADF. */
static int
mq_get(uint64_t fd, int fflag, struct file **fpp, struct mqueue **mqp)
{
        struct file *fp;

        if ((fp = fd_get(curproc, (int)fd)) == NULL)
                return EBADF;
        if ((*mqp = mq_of(fp)) == NULL || (fp->f_flag & fflag) != fflag) {
                frele(fp);
                return EBADF;
        }
        *fpp = fp;
        return 0;
}

/*
 * Wait on sv, under mq_mtx, until woken, the time runs out (ETIMEDOUT),
 * or a signal (EINTR, ERESTART). mq_mtx is held again on return.
 */
static int
mq_sleep(struct mqueue *mq, struct sv *sv)
{
        struct lwp *l = curlwp;
        int r;

        if (l->l_timedout)
                return ETIMEDOUT;
        if (sv_wait_mutex_sig(sv, &mq->mq_mtx) != 0 && !l->l_timedout &&
            (r = sig_sleep_check()) != 0) {
                mutex_lock(&mq->mq_mtx);
                return r == 1 ? EINTR : ERESTART;
        }
        mutex_lock(&mq->mq_mtx);
        return 0;
}

/*
 * mq_timedsend(fd, msg, len, prio, rel): queue a message, waiting for
 * room unless the descriptor is non-blocking (EAGAIN), for at most rel
 * if it is given (ETIMEDOUT).
 */
int
sys_mq_timedsend(const uint64_t *args, uint64_t *rv __unused)
{
        size_t len = (size_t)args[2];
        unsigned int prio = (unsigned int)args[3];
        struct prochandle *notify = NULL;
        struct mqmsg *m, **link;
        struct mqueue *mq;
        struct file *fp;
        int64_t id = 0;
        long ticks = -1;
        int how = 0, signo = 0, timing = 0, error;
        union sigval value = { 0 };

        if (args[3] >= MQ_PRIO_MAX)
                return EINVAL;
        if ((error = mq_get(args[0], FWRITE, &fp, &mq)) != 0)
                return error;
        if (len > (size_t)mq->mq_msgsize) {
                frele(fp);
                return EMSGSIZE;
        }
        m = kmem_alloc(sizeof(*m) + len, KM_SLEEP);
        m->mm_len = len;
        m->mm_prio = prio;
        if ((error = copyin((const void *)(uintptr_t)args[1], m->mm_data,
            len)) != 0)
                goto out;

        mutex_lock(&mq->mq_mtx);
        while (mq->mq_curmsgs >= mq->mq_maxmsg) {
                if ((fp->f_flag & FNONBLOCK) != 0) {
                        error = EAGAIN;
                        break;
                }
                if (!timing) {
                        /* The timeout is looked at only if we must wait. */
                        if (args[4] != 0 && (error = lwp_timeout_ticks(args[4],
                            &ticks)) != 0)
                                break;
                        if (ticks == 0) {
                                error = ETIMEDOUT;
                                break;
                        }
                        id = lwp_timeout_start(ticks);
                        timing = 1;
                }
                if ((error = mq_sleep(mq, &mq->mq_wsv)) != 0)
                        break;
        }
        if (error == 0) {
                for (link = &mq->mq_msgs; *link != NULL &&
                    (*link)->mm_prio >= prio; link = &(*link)->mm_next)
                        continue;
                m->mm_next = *link;
                *link = m;
                m = NULL;
                if (mq->mq_curmsgs++ == 0 && mq->mq_nrecv == 0 &&
                    mq_registered(mq)) {
                        how = mq->mq_nhow;
                        signo = mq->mq_nsigno;
                        value = mq->mq_nvalue;
                        notify = mq_unregister(mq);
                }
        }
        mutex_unlock(&mq->mq_mtx);
        if (timing)
                lwp_timeout_stop(id);
        if (error == 0) {
                sv_broadcast(&mq->mq_rsv);
                pollwakeup(&mq->mq_ph);
        }
        if (notify != NULL) {
                if (how == MQN_SIGNAL) {
                        siginfo_t si;

                        memset(&si, 0, sizeof(si));
                        si.si_signo = signo;
                        si.si_code = SI_MESGQ;
                        si.si_pid = curproc->p_pid;
                        si.si_uid = (int32_t)CRED()->cr_ruid;
                        si.si_value = value;
                        proc_handle_signal(notify, signo, &si);
                }
                proc_handle_rele(notify);
        }
out:
        if (m != NULL)
                kmem_free(m, sizeof(*m) + len);
        frele(fp);
        return error;
}

/*
 * mq_timedreceive(fd, msg, len, prio, rel): take the oldest message of
 * the highest priority, waiting as mq_timedsend does for one to come.
 * len must be at least the queue's message size (EMSGSIZE). Returns the
 * message's length, and its priority through prio if that is not NULL.
 */
int
sys_mq_timedreceive(const uint64_t *args, uint64_t *rv)
{
        struct mqmsg *m = NULL;
        struct mqueue *mq;
        struct file *fp;
        int64_t id = 0;
        long ticks = -1;
        int timing = 0, error;

        if ((error = mq_get(args[0], FREAD, &fp, &mq)) != 0)
                return error;
        if ((size_t)args[2] < (size_t)mq->mq_msgsize) {
                frele(fp);
                return EMSGSIZE;
        }
        mutex_lock(&mq->mq_mtx);
        while (mq->mq_curmsgs == 0) {
                if ((fp->f_flag & FNONBLOCK) != 0) {
                        error = EAGAIN;
                        break;
                }
                if (!timing) {
                        if (args[4] != 0 && (error = lwp_timeout_ticks(args[4],
                            &ticks)) != 0)
                                break;
                        if (ticks == 0) {
                                error = ETIMEDOUT;
                                break;
                        }
                        id = lwp_timeout_start(ticks);
                        timing = 1;
                }
                mq->mq_nrecv++;
                error = mq_sleep(mq, &mq->mq_rsv);
                mq->mq_nrecv--;
                if (error != 0)
                        break;
        }
        if (error == 0) {
                m = mq->mq_msgs;
                mq->mq_msgs = m->mm_next;
                mq->mq_curmsgs--;
        }
        mutex_unlock(&mq->mq_mtx);
        if (timing)
                lwp_timeout_stop(id);
        if (m != NULL) {
                sv_broadcast(&mq->mq_wsv);
                pollwakeup(&mq->mq_ph);
                /* A message whose copying out fails is lost, as on Linux. */
                error = copyout(m->mm_data, (void *)(uintptr_t)args[1],
                    m->mm_len);
                if (error == 0 && args[3] != 0)
                        error = copyout(&m->mm_prio,
                            (void *)(uintptr_t)args[3], sizeof(m->mm_prio));
                if (error == 0)
                        rv[0] = (uint64_t)m->mm_len;
                kmem_free(m, sizeof(*m) + m->mm_len);
        }
        frele(fp);
        return error;
}

/*
 * mq_notify(fd, how, signo, value): register the caller (MQN_NONE,
 * MQN_SIGNAL with signo and value), EBUSY if another process is; or
 * remove the caller's registration (MQN_REMOVE).
 */
int
sys_mq_notify(const uint64_t *args, uint64_t *rv __unused)
{
        int how = (int)args[1], signo = (int)args[2], error = 0;
        struct prochandle *own, *old = NULL;
        struct mqueue *mq;
        struct file *fp;

        if (how != MQN_REMOVE && how != MQN_NONE && how != MQN_SIGNAL)
                return EINVAL;
        if (how == MQN_SIGNAL && (signo <= 0 || signo > MAXSIG))
                return EINVAL;
        if ((error = mq_get(args[0], 0, &fp, &mq)) != 0)
                return error;
        own = proc_handle_hold();
        mutex_lock(&mq->mq_mtx);
        if (how == MQN_REMOVE) {
                if (mq->mq_nproc == own)
                        old = mq_unregister(mq);
        } else if (mq_registered(mq)) {
                error = EBUSY;
        } else {
                old = mq_unregister(mq);        /* a lapsed one */
                mq->mq_nproc = own;
                own = NULL;
                mq->mq_nhow = how;
                mq->mq_nsigno = signo;
                mq->mq_nvalue.sival_ptr = (void *)(uintptr_t)args[3];
        }
        mutex_unlock(&mq->mq_mtx);
        if (old != NULL)
                proc_handle_rele(old);
        if (own != NULL)
                proc_handle_rele(own);
        frele(fp);
        return error;
}

/*
 * mq_getsetattr(fd, new, old): the queue's attributes and the
 * descriptor's O_NONBLOCK through old, then O_NONBLOCK from new; either
 * may be NULL. The limits cannot change.
 */
int
sys_mq_getsetattr(const uint64_t *args, uint64_t *rv __unused)
{
        struct mq_attr o, n;
        struct mqueue *mq;
        struct file *fp;
        int error = 0;

        if ((error = mq_get(args[0], 0, &fp, &mq)) != 0)
                return error;
        memset(&o, 0, sizeof(o));
        o.mq_flags = (fp->f_flag & FNONBLOCK) != 0 ? O_NONBLOCK : 0;
        o.mq_maxmsg = mq->mq_maxmsg;
        o.mq_msgsize = mq->mq_msgsize;
        mutex_lock(&mq->mq_mtx);
        o.mq_curmsgs = mq->mq_curmsgs;
        mutex_unlock(&mq->mq_mtx);
        if (args[1] != 0 && (error = copyin((const void *)(uintptr_t)args[1],
            &n, sizeof(n))) == 0) {
                if ((n.mq_flags & O_NONBLOCK) != 0)
                        fp->f_flag |= FNONBLOCK;
                else
                        fp->f_flag &= ~FNONBLOCK;
        }
        if (error == 0 && args[2] != 0)
                error = copyout(&o, (void *)(uintptr_t)args[2], sizeof(o));
        frele(fp);
        return error;
}
