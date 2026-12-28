/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * epoll_create(flags), epoll_ctl(epfd, op, fd, event) and
 * epoll_wait(epfd, events, maxevents, ms, sigmask): Linux's interface,
 * over poll's heads (<sys/poll.h>).
 *
 * An instance is a vnode of its own, which a descriptor opens. Each
 * item it watches is one (file, descriptor) pair, registered on the
 * file's poll head from ADD until DEL, the file's last close, or the
 * instance's; it holds no reference to the file. A wakeup on the head
 * puts the item on the instance's ready list (ep_wake); a wait takes
 * the list, asks each item's file again (poll_file), reports those
 * with events, and puts back the level-triggered ones, so the next wait
 * asks again. A wakeup while a wait is asking marks the item to be put
 * back (ei_again), so none is lost between the asking and the list.
 * Wakeups say nothing of which events changed, so an item queued for
 * another reason is asked and dropped, and an edge-triggered one may be
 * reported again.
 *
 * An instance cannot watch an instance: the poll head order below then
 * has no cycle. A file with no poll head (it never waits: regular files
 * and directories) is EPERM, as on Linux.
 *
 * Locking (doc/design/lock-order.md):
 *   epoll_lock     ctl, a file's last close, an instance's teardown;
 *                  every file's f_epitems.
 *   ep_mtx         the instance's items and their registrations. Held
 *                  across a wait's asking (VOP_POLL), so a file whose
 *                  last close is removing its items waits for it.
 *   ep_slock       (spin) the ready list, ei_ready, ei_again, ei_armed;
 *                  taken by ep_wake under the watched head's lock,
 *                  before the instance's own head's.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/epoll.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/kmem.h>
#include <sys/param.h>
#include <sys/poll.h>
#include <sys/proc.h>
#include <sys/specvn.h>
#include <sys/spinlock.h>
#include <sys/synch.h>
#include <sys/sysent.h>
#include <sys/systm.h>
#include <sys/vnode.h>

struct epoll;

struct epitem {
        struct epitem   *ei_next;       /* on ep_items, ep_mtx */
        struct epitem   *ei_fnext;      /* on the file's f_epitems, epoll_lock */
        struct epitem   *ei_rnext;      /* on ep_ready (or a wait's list) */
        struct epoll    *ei_ep;
        struct file     *ei_fp;         /* not held */
        int             ei_fd;
        uint32_t        ei_events;      /* asked for, with the flags, ep_mtx */
        uint64_t        ei_data;        /* ep_mtx */
        int             ei_ready;       /* on ep_ready or being asked, ep_slock */
        int             ei_again;       /* woken while being asked, ep_slock */
        int             ei_armed;       /* 0 after a one-shot event, ep_slock */
        struct polldat  ei_pd;
};

struct epoll {
        struct specattr ep_attr;        /* first: the spec operations' v_data */
        struct vnode    ep_vnode;
        struct mutex    ep_mtx;
        struct epitem   *ep_items;      /* ep_mtx */
        int             ep_nitems;      /* ep_mtx */
        struct spinlock ep_slock;
        struct epitem   *ep_ready;      /* ep_slock */
        struct epitem   **ep_rtail;     /* ep_slock */
        struct sv       ep_sv;          /* waiters, with ep_slock */
        struct pollhead ep_ph;          /* poll() of the instance */
};

static struct mutex epoll_lock;

static const struct vnodeops ep_ops;

void
epoll_init(void)
{
        mutex_init(&epoll_lock, "epoll");
}

/* Linux's event bits to poll's, and back for what was asked. */
static short
ep_to_poll(uint32_t e)
{
        short p = (short)(e & (EPOLLIN | EPOLLPRI | EPOLLOUT | EPOLLRDNORM |
            EPOLLRDBAND));

        if ((e & EPOLLWRNORM) != 0)
                p |= POLLOUT;
        if ((e & EPOLLWRBAND) != 0)
                p |= POLLWRBAND;
        return p;
}

static uint32_t
poll_to_ep(short rev, uint32_t asked)
{
        uint32_t e = (uint32_t)rev & (POLLIN | POLLPRI | POLLOUT |
            POLLRDNORM | POLLRDBAND | POLLERR | POLLHUP);

        if ((rev & POLLOUT) != 0)
                e |= EPOLLWRNORM;
        if ((rev & POLLWRBAND) != 0)
                e |= EPOLLWRBAND;
        return e & (asked | EPOLLERR | EPOLLHUP);
}

/* Put ei at the end of the ready list. ep_slock is held. */
static void
ep_enqueue(struct epoll *ep, struct epitem *ei)
{
        ei->ei_ready = 1;
        ei->ei_rnext = NULL;
        *ep->ep_rtail = ei;
        ep->ep_rtail = &ei->ei_rnext;
}

/*
 * A wakeup on a watched file's head (whose lock is held): queue the
 * item, or mark it to be queued again if a wait is asking it now.
 */
static void
ep_wake(struct polldat *pd)
{
        struct epitem *ei = pd->pd_arg;
        struct epoll *ep = ei->ei_ep;

        (void)spin_lock(&ep->ep_slock);
        if (ei->ei_armed) {
                if (ei->ei_ready)
                        ei->ei_again = 1;
                else
                        ep_enqueue(ep, ei);
        }
        spin_unlock(&ep->ep_slock, 0);
        sv_broadcast(&ep->ep_sv);
        pollwakeup(&ep->ep_ph);
}

/* Register ei on ph, leaving any head it was on. ep_mtx is held. */
static void
ep_rehead(struct epitem *ei, struct pollhead *ph)
{
        if (ei->ei_pd.pd_head == ph)
                return;
        poll_unregister(&ei->ei_pd);
        if (ph != NULL)
                poll_register(&ei->ei_pd, ph);
}

/*
 * Take ei out of its instance and its file. epoll_lock and ep_mtx are
 * held, so no wait is asking it; after the unregistration no wakeup
 * can reach it.
 */
static void
ep_remove(struct epoll *ep, struct epitem *ei)
{
        struct epitem **link;
        int s;

        poll_unregister(&ei->ei_pd);
        s = spin_lock(&ep->ep_slock);
        if (ei->ei_ready) {
                for (link = &ep->ep_ready; *link != ei;
                    link = &(*link)->ei_rnext)
                        continue;
                *link = ei->ei_rnext;
                if (ep->ep_rtail == &ei->ei_rnext)
                        ep->ep_rtail = link;
        }
        spin_unlock(&ep->ep_slock, s);
        for (link = &ep->ep_items; *link != ei; link = &(*link)->ei_next)
                continue;
        *link = ei->ei_next;
        ep->ep_nitems--;
        for (link = &ei->ei_fp->f_epitems; *link != ei;
            link = &(*link)->ei_fnext)
                continue;
        *link = ei->ei_fnext;
        kmem_free(ei, sizeof(*ei));
}

/*
 * Ask the ready items again. With buf, report up to max of those with
 * events there, disarm one-shot ones and keep the level-triggered ones
 * ready; without, only count (up to max) those with events, keeping
 * them ready as they are. Returns the count. Those kept go to the end
 * of the list, and those not asked (max reached) back to its front, so
 * a wait that cannot take every ready item takes the others next.
 */
static int
ep_collect(struct epoll *ep, struct epoll_event *buf, int max)
{
        struct epitem *list, *ei;
        int n = 0, s;

        mutex_lock(&ep->ep_mtx);
        s = spin_lock(&ep->ep_slock);
        list = ep->ep_ready;
        ep->ep_ready = NULL;
        ep->ep_rtail = &ep->ep_ready;
        for (ei = list; ei != NULL; ei = ei->ei_rnext)
                ei->ei_again = 0;       /* they stay ei_ready: being asked */
        spin_unlock(&ep->ep_slock, s);
        while ((ei = list) != NULL) {
                struct pollhead *ph;
                uint32_t ev = 0;
                int keep = 0;

                if (n >= max)
                        break;
                list = ei->ei_rnext;
                ev = poll_to_ep(poll_file(ei->ei_fp,
                    ep_to_poll(ei->ei_events), &ph), ei->ei_events);
                ep_rehead(ei, ph);
                s = spin_lock(&ep->ep_slock);
                if (ev != 0 && ei->ei_armed) {
                        if (buf == NULL) {
                                keep = 1;
                        } else {
                                buf[n].events = ev;
                                buf[n].data.u64 = ei->ei_data;
                                if ((ei->ei_events & EPOLLONESHOT) != 0)
                                        ei->ei_armed = 0;
                                else if ((ei->ei_events & EPOLLET) == 0)
                                        keep = 1;
                        }
                        n++;
                }
                if (ei->ei_again && ei->ei_armed)
                        keep = 1;
                ei->ei_again = 0;
                if (keep)
                        ep_enqueue(ep, ei);
                else
                        ei->ei_ready = 0;
                spin_unlock(&ep->ep_slock, s);
        }
        if (list != NULL) {
                /* Not asked: still ready, ahead of the rest. */
                s = spin_lock(&ep->ep_slock);
                for (ei = list; ; ei = ei->ei_rnext) {
                        ei->ei_again = 0;
                        if (ei->ei_rnext == NULL)
                                break;
                }
                ei->ei_rnext = ep->ep_ready;
                if (ep->ep_ready == NULL)
                        ep->ep_rtail = &ei->ei_rnext;
                ep->ep_ready = list;
                spin_unlock(&ep->ep_slock, s);
        }
        mutex_unlock(&ep->ep_mtx);
        return n;
}

/* The instance behind a file, or NULL if it is not one. */
static struct epoll *
ep_of(struct file *fp)
{
        return fp->f_vnode->v_op == &ep_ops ? fp->f_vnode->v_data : NULL;
}

static int
ep_close(struct vnode *vp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
ep_rw(struct vnode *vp __unused, struct uio *uio __unused, int flags __unused,
    struct cred *cr __unused)
{
        return EINVAL;
}

/* poll() of the instance: readable while an item has events. */
static int
ep_poll(struct vnode *vp, short events, short *reventsp,
    struct pollhead **phpp, struct cred *cr __unused)
{
        struct epoll *ep = vp->v_data;

        *reventsp = ep_collect(ep, NULL, 1) != 0 ?
            events & (POLLIN | POLLRDNORM) : 0;
        *phpp = &ep->ep_ph;
        return 0;
}

/* The last reference: let every watched file go, and free it. */
static int
ep_inactive(struct vnode *vp, struct cred *cr __unused)
{
        struct epoll *ep = vp->v_data;

        mutex_lock(&epoll_lock);
        mutex_lock(&ep->ep_mtx);
        while (ep->ep_items != NULL)
                ep_remove(ep, ep->ep_items);
        mutex_unlock(&ep->ep_mtx);
        mutex_unlock(&epoll_lock);
        vn_destroy(vp);
        kmem_free(ep, sizeof(*ep));
        return 0;
}

static const struct vnodeops ep_ops = {
        NULL, ep_close, ep_rw, ep_rw, spec_getattr, spec_setattr,
        spec_access, spec_lookup, spec_create, spec_name1, spec_link,
        spec_rename, spec_mkdir, spec_name1, spec_readdir, spec_symlink,
        spec_readlink, spec_fsync, ep_inactive, spec_putpage, spec_reclaim,
        spec_getpage, ep_poll, NULL, NULL, NULL
};

/* A file's last close: it leaves every instance watching it. */
void
epoll_file_close(struct file *fp)
{
        mutex_lock(&epoll_lock);
        while (fp->f_epitems != NULL) {
                struct epoll *ep = fp->f_epitems->ei_ep;

                mutex_lock(&ep->ep_mtx);
                ep_remove(ep, fp->f_epitems);
                mutex_unlock(&ep->ep_mtx);
        }
        mutex_unlock(&epoll_lock);
}

/* epoll_create(flags): a new instance, EPOLL_CLOEXEC its only flag. */
int
sys_epoll_create(const uint64_t *args, uint64_t *rv)
{
        int flags = (int)args[0], fd, error;
        struct epoll *ep;
        struct file *fp;

        if ((flags & ~EPOLL_CLOEXEC) != 0)
                return EINVAL;
        ep = kmem_zalloc(sizeof(*ep), KM_SLEEP);
        mutex_init(&ep->ep_mtx, "epoll inst");
        spinlock_init(&ep->ep_slock, "epoll ready");
        sv_init(&ep->ep_sv, "epoll");
        pollhead_init(&ep->ep_ph);
        ep->ep_rtail = &ep->ep_ready;
        specattr_init(&ep->ep_attr, 0600, CRED()->cr_uid, CRED()->cr_gid, 0);
        vn_init(&ep->ep_vnode, NULL, VNON, &ep_ops, ep);
        VN_HOLD(&ep->ep_vnode);
        fp = falloc(&ep->ep_vnode, FREAD | FWRITE);
        error = fd_alloc_flags(curproc, fp, 0,
            (flags & EPOLL_CLOEXEC) != 0 ? FD_CLOEXEC : 0, &fd);
        if (error != 0) {
                frele(fp);
                return error;
        }
        rv[0] = (uint64_t)fd;
        return 0;
}

/* ADD, MOD, DEL. epoll_lock and ep_mtx are held. */
static int
ep_ctl(struct epoll *ep, int op, struct file *fp, int fd,
    const struct epoll_event *ev)
{
        struct epitem *ei;
        struct pollhead *ph;
        short rev;
        int s;

        for (ei = ep->ep_items; ei != NULL; ei = ei->ei_next)
                if (ei->ei_fp == fp && ei->ei_fd == fd)
                        break;
        switch (op) {
        case EPOLL_CTL_ADD:
                if (ei != NULL)
                        return EEXIST;
                if (ep->ep_nitems >= EPOLL_MAXITEMS)
                        return ENOSPC;
                rev = poll_file(fp, ep_to_poll(ev->events), &ph);
                if (ph == NULL)
                        return EPERM;
                ei = kmem_zalloc(sizeof(*ei), KM_SLEEP);
                ei->ei_ep = ep;
                ei->ei_fp = fp;
                ei->ei_fd = fd;
                ei->ei_events = ev->events;
                ei->ei_data = ev->data.u64;
                ei->ei_armed = 1;
                ei->ei_pd.pd_wake = ep_wake;
                ei->ei_pd.pd_arg = ei;
                ei->ei_next = ep->ep_items;
                ep->ep_items = ei;
                ep->ep_nitems++;
                ei->ei_fnext = fp->f_epitems;
                fp->f_epitems = ei;
                poll_register(&ei->ei_pd, ph);
                break;
        case EPOLL_CTL_MOD:
                if (ei == NULL)
                        return ENOENT;
                if ((ev->events & EPOLLEXCLUSIVE) != 0)
                        return EINVAL;
                ei->ei_events = ev->events;
                ei->ei_data = ev->data.u64;
                rev = poll_file(fp, ep_to_poll(ev->events), &ph);
                ep_rehead(ei, ph);
                break;
        case EPOLL_CTL_DEL:
                if (ei == NULL)
                        return ENOENT;
                ep_remove(ep, ei);
                return 0;
        default:
                return EINVAL;
        }
        /* Armed, and ready now if it has events now. */
        s = spin_lock(&ep->ep_slock);
        ei->ei_armed = 1;
        if (poll_to_ep(rev, ei->ei_events) != 0 && !ei->ei_ready)
                ep_enqueue(ep, ei);
        spin_unlock(&ep->ep_slock, s);
        if (ei->ei_ready) {
                sv_broadcast(&ep->ep_sv);
                pollwakeup(&ep->ep_ph);
        }
        return 0;
}

/* epoll_ctl(epfd, op, fd, event): event is not read for DEL. */
int
sys_epoll_ctl(const uint64_t *args, uint64_t *rv __unused)
{
        int epfd = (int)args[0], op = (int)args[1], fd = (int)args[2];
        struct epoll_event ev = { 0, { 0 } };
        struct file *epf, *fp;
        struct epoll *ep;
        int error;

        if (op != EPOLL_CTL_DEL && (error = copyin((void *)(uintptr_t)args[3],
            &ev, sizeof(ev))) != 0)
                return error;
        if ((epf = fd_get(curproc, epfd)) == NULL)
                return EBADF;
        if ((fp = fd_get(curproc, fd)) == NULL) {
                frele(epf);
                return EBADF;
        }
        if ((ep = ep_of(epf)) == NULL || ep_of(fp) != NULL) {
                error = EINVAL;         /* not an instance; or nested */
        } else {
                mutex_lock(&epoll_lock);
                mutex_lock(&ep->ep_mtx);
                error = ep_ctl(ep, op, fp, fd, &ev);
                mutex_unlock(&ep->ep_mtx);
                mutex_unlock(&epoll_lock);
        }
        /* Unlocked: either may now be a last close (epoll_file_close). */
        frele(fp);
        frele(epf);
        return error;
}

/*
 * epoll_wait(epfd, events, maxevents, ms, sigmask): wait up to ms
 * milliseconds (forever if negative) for events, with sigmask (unless
 * NULL) held for the wait alone, as pollsys holds it.
 */
int
sys_epoll_wait(const uint64_t *args, uint64_t *rv)
{
        struct lwp *l = curlwp;
        int maxevents = (int)args[2], timeout = (int)args[3];
        int n = 0, error = 0, timing = 0, max, s, r;
        struct epoll_event *buf;
        struct file *epf;
        struct epoll *ep;
        int64_t id = 0;
        long ticks;

        if (maxevents <= 0)
                return EINVAL;
        if ((epf = fd_get(curproc, (int)args[0])) == NULL)
                return EBADF;
        if ((ep = ep_of(epf)) == NULL) {
                frele(epf);
                return EINVAL;
        }
        /* Milliseconds to ticks, rounded up, and one more, as poll. */
        if (timeout < 0)
                ticks = -1;
        else if (timeout == 0)
                ticks = 0;
        else
                ticks = ((long)timeout * HZ + 999) / 1000 + 1;
        if (args[4] != 0 && (error = sig_wait_mask(args[4])) != 0) {
                frele(epf);
                return error;
        }
        max = maxevents < EPOLL_MAXBATCH ? maxevents : EPOLL_MAXBATCH;
        buf = kmem_alloc((size_t)max * sizeof(*buf), KM_SLEEP);
        for (;;) {
                n = ep_collect(ep, buf, max);
                if (n != 0 || ticks == 0 || (timing && l->l_timedout))
                        break;
                if (!timing) {
                        id = lwp_timeout_start(ticks);
                        timing = 1;
                }
                s = spin_lock(&ep->ep_slock);
                while (ep->ep_ready == NULL && !l->l_timedout) {
                        if (sv_wait_sig(&ep->ep_sv, &ep->ep_slock, s) != 0 &&
                            !l->l_timedout && (r = sig_sleep_check()) != 0) {
                                error = r == 1 ? EINTR : ERESTART;
                                goto woken;
                        }
                        s = spin_lock(&ep->ep_slock);
                }
                spin_unlock(&ep->ep_slock, s);
        }
woken:
        if (timing)
                lwp_timeout_stop(id);
        if (error == 0 && n != 0)
                error = copyout(buf, (void *)(uintptr_t)args[1],
                    (size_t)n * sizeof(*buf));
        if (error == 0)
                rv[0] = (uint64_t)n;
        kmem_free(buf, (size_t)max * sizeof(*buf));
        if (args[4] != 0)
                sig_wait_mask_end(error);
        frele(epf);
        return error;
}
