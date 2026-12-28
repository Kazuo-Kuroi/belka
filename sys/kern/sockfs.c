/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-17
 * SPDX-License-Identifier: MIT
 */

/* Connected local stream sockets and their urgent data. */

#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/kmem.h>
#include <sys/poll.h>
#include <sys/proc.h>
#include <sys/signal.h>
#include <sys/socket.h>
#include <sys/specvn.h>
#include <sys/sysent.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#define SOCK_BUFSIZE    4096
#define SOCK_MAXRIGHTS  253             /* descriptors in one message */
#define SOCK_INFLIGHT   1024            /* queued at one end */

struct sockpair;

/*
 * Descriptors passed (SCM_RIGHTS): file references riding with the
 * byte of the stream at sr_at, the first their sendmsg() wrote.
 */
struct sockrights {
        struct sockrights *sr_next;
        struct sockrights *sr_gnext;    /* rights_all, if sr_nsock */
        struct sockrights **sr_gprev;
        struct sockend  *sr_end;        /* queued to it */
        uint64_t        sr_at;
        unsigned int    sr_n;
        unsigned int    sr_nsock;       /* of them, local sockets */
        struct file     *sr_f[];
};

struct sockend {
        struct specattr se_attr;
        struct vnode    se_vnode;
        struct sockpair *se_pair;
        struct sockend  *se_peer;
        struct sockowner se_owner;
        struct pollhead se_poll;
        struct pollhead *se_notify;    /* connected pathname socket's head */
        struct ucred    se_peercred;    /* SO_PEERCRED: fixed before use */
        struct sv       se_wait;
        size_t          se_head;
        size_t          se_count;
        size_t          se_before;      /* normal bytes preceding the mark */
        int             se_closed;
        int             se_marked;
        int             se_urgent;
        char            se_oob;
        uint64_t        se_in, se_out;  /* bytes ever queued, and taken */
        struct sockrights *se_rights;   /* in stream order */
        struct file     *se_file;       /* the end's one open file */
        unsigned int    se_nrights;     /* descriptors in them */
        char            se_data[SOCK_BUFSIZE];
};

struct sockpair {
        struct mutex    sp_lock;
        unsigned int    sp_refs;
        struct sockend  sp_end[2];
};

struct sockpending {
        struct sockpending *sk_next;
        struct file     *sk_file;
        struct sockaddr_un sk_addr;
};

struct localsock {
        struct specattr ls_attr;
        struct vnode    ls_vnode;
        struct vnode    *ls_name;
        struct localsock *ls_next;
        struct sockaddr_un ls_addr;
        struct file     *ls_connection;
        struct pollhead ls_poll;
        struct sv       ls_wait;
        struct sockpending *ls_first;
        struct sockpending *ls_last;
        unsigned int    ls_backlog;
        unsigned int    ls_pending;
        struct ucred    ls_cred;        /* the listener, at listen() */
};

static const struct vnodeops sock_ops, local_ops;
static struct mutex local_lock;
static struct localsock *local_names;

/*
 * Queued rights that hold local sockets, for sock_gc(): rights_lock
 * guards the list, each file's f_inflight, and rights_gen, which counts
 * the rights taken off a queue.
 */
static struct mutex rights_lock, gc_lock;
static struct sockrights *rights_all;
static unsigned int rights_nrec, rights_nsock;
static uint64_t rights_gen;
static volatile int gc_again;

void
sock_init(void)
{
        mutex_init(&local_lock, "socknames");
        mutex_init(&rights_lock, "sockrights");
        mutex_init(&gc_lock, "sockgc");
}

/* The file of fd if it is a TPI socket, held; else NULL. */
static struct file *
tpi_file(int fd)
{
        struct file *fp = fd_get(curproc, fd);

        if (fp != NULL && !tpisock_is(fp->f_vnode)) {
                frele(fp);
                fp = NULL;
        }
        return fp;
}

/* Once connected, the front file holds the data endpoint until close. */
static struct vnode *
sock_resolve(struct vnode *vp)
{
        if (vp->v_op == &local_ops) {
                struct localsock *local = vp->v_data;

                mutex_lock(&local_lock);
                vp = local->ls_connection != NULL ?
                    local->ls_connection->f_vnode : NULL;
                mutex_unlock(&local_lock);
        }
        return vp;
}

/* The attributes are the first member so the spec operations share them. */
static struct sockend *
sock_end(struct vnode *vp)
{
        return vp->v_data;
}

static void
sock_wakeup(struct sockend *end)
{
        sv_broadcast(&end->se_wait);
        pollwakeup(&end->se_poll);
        if (end->se_notify != NULL)
                pollwakeup(end->se_notify);
}

static int
sock_sleep(struct sockend *end, int flags)
{
        struct mutex *lock = &end->se_pair->sp_lock;
        int action;

        if ((flags & MSG_DONTWAIT) != 0)
                return EAGAIN;
        action = sv_wait_mutex_sig(&end->se_wait, lock) != 0 ?
            sig_sleep_check() : 0;
        mutex_lock(lock);
        return action == 0 ? 0 : action == 2 ? ERESTART : sig_restart(EINTR);
}

int
sock_fcntl(struct vnode *vp, int cmd, int arg, uint64_t *rv)
{
        struct sockowner owner, old;
        struct sockend *end;
        int error;

        vp = sock_resolve(vp);
        if (vp == NULL)
                return ENOTCONN;
        if (vp->v_op != &sock_ops)
                return ENOTSOCK;
        end = sock_end(vp);
        if (cmd == F_SETOWN &&
            (error = sockowner_set(&owner, (pid_t)arg, CRED())) != 0)
                return error;
        mutex_lock(&end->se_pair->sp_lock);
        if (cmd == F_GETOWN) {
                *rv = (uint64_t)end->se_owner.so_id;
                mutex_unlock(&end->se_pair->sp_lock);
                return 0;
        }
        old = end->se_owner;
        end->se_owner = owner;
        mutex_unlock(&end->se_pair->sp_lock);
        if (old.so_cred != NULL)
                crfree(old.so_cred);
        return 0;
}

/* The last file at this endpoint closed. The peer can drain its queue. */
/* Whether fp is a local socket: a pair's end, or one socket() made. */
static int
is_sockfile(const struct file *fp)
{
        return fp->f_vnode->v_op == &sock_ops ||
            fp->f_vnode->v_op == &local_ops;
}

/* r queued to end, its sockets on rights_all. The pair's lock is held. */
static void
rights_register(struct sockrights *r, struct sockend *end)
{
        r->sr_end = end;
        if (r->sr_nsock == 0)
                return;
        mutex_lock(&rights_lock);
        r->sr_gnext = rights_all;
        r->sr_gprev = &rights_all;
        if (rights_all != NULL)
                rights_all->sr_gprev = &r->sr_gnext;
        rights_all = r;
        rights_nrec++;
        rights_nsock += r->sr_nsock;
        for (unsigned int i = 0; i < r->sr_n; i++)
                if (is_sockfile(r->sr_f[i]))
                        r->sr_f[i]->f_inflight++;
        mutex_unlock(&rights_lock);
}

/* r taken off its queue. rights_lock is held. */
static void
rights_unregister_locked(struct sockrights *r)
{
        rights_gen++;
        if (r->sr_nsock == 0 || r->sr_gprev == NULL)
                return;
        *r->sr_gprev = r->sr_gnext;
        if (r->sr_gnext != NULL)
                r->sr_gnext->sr_gprev = r->sr_gprev;
        r->sr_gprev = NULL;
        rights_nrec--;
        rights_nsock -= r->sr_nsock;
        for (unsigned int i = 0; i < r->sr_n; i++)
                if (r->sr_f[i] != NULL && is_sockfile(r->sr_f[i]))
                        r->sr_f[i]->f_inflight--;
}

/* A queue's rights, taken off it. The pair's lock is held. */
static void
rights_unregister(struct sockrights *r)
{
        mutex_lock(&rights_lock);
        for (; r != NULL; r = r->sr_next)
                rights_unregister_locked(r);
        mutex_unlock(&rights_lock);
}

/*
 * Descriptors no one will receive: their references dropped, with no
 * socket's lock held (one may be a socket of the same pair). Dropping
 * one may leave others reachable only from queues no one can read.
 */
static void
rights_free(struct sockrights *r)
{
        int socks = 0;

        while (r != NULL) {
                struct sockrights *next = r->sr_next;

                socks |= r->sr_nsock != 0;
                for (unsigned int i = 0; i < r->sr_n; i++)
                        if (r->sr_f[i] != NULL)
                                frele(r->sr_f[i]);
                kmem_free(r, sizeof(*r) + r->sr_n * sizeof(r->sr_f[0]));
                r = next;
        }
        if (socks)
                sock_gc();
}

/*
 * --- Sockets in flight that no one can reach. ---
 *
 * A socket passed and not yet received is held by the queue it waits
 * in. If that queue's own socket is in flight too, and so on round,
 * with no process holding any of them, none can ever be received: a
 * cycle no close will break. sock_gc() runs when a descriptor of a
 * socket in flight is closed, or queued sockets are dropped. It takes
 * a snapshot of the sockets in flight (the nodes), each held:
 *
 * - A node is a candidate if every reference to it is accounted for by
 *   the snapshot: a queue's (in flight), or a connected socket() file's
 *   hold on its pair end (ls_connection), that file being a node.
 * - Live: a node that is not a candidate; one in the queue of a live
 *   end; a live socket() file's end.
 * - The rest are garbage: their ends' queues are dropped, which breaks
 *   each cycle, and the references then fall away.
 *
 * Only a receive moves a reference out of a queue to a process, and
 * each bumps rights_gen: if it moved, the snapshot is stale and nothing
 * is dropped (the close that ends a receive's process comes back here).
 * The drop is made holding rights_lock, so no receive comes between the
 * check and it; the pairs' locks, taken after it against the usual
 * order, are only tried.
 */
struct gcnode {
        struct file     *g_fp;
        struct file     *g_conn;        /* a socket() file's end file */
        unsigned int    g_internal;     /* references the snapshot has */
        uint8_t         g_cand, g_live;
};

struct gcocc {
        unsigned int    o_file;         /* node in flight */
        unsigned int    o_holder;       /* node whose queue holds it */
};

static unsigned int
gc_node(struct gcnode *n, unsigned int *nn, struct file *fp)
{
        for (unsigned int i = 0; i < *nn; i++)
                if (n[i].g_fp == fp)
                        return i;
        fhold(fp);
        memset(&n[*nn], 0, sizeof(n[0]));
        n[*nn].g_fp = fp;
        return (*nn)++;
}

static int
gc_pass(void)
{
        struct gcnode *n = NULL;
        struct gcocc *o = NULL;
        struct sockpair **locked = NULL;
        struct sockrights *drop = NULL;
        unsigned int nn = 0, no = 0, nl = 0, maxn, maxo, ndead = 0;
        uint64_t gen;
        int changed, done = 1;

        /* The snapshot. */
        mutex_lock(&rights_lock);
        maxo = rights_nsock;
        mutex_unlock(&rights_lock);
        if (maxo == 0)
                return 1;
        maxn = 3 * maxo;                /* in flight, holders, ends */
        n = kmem_alloc(maxn * sizeof(*n), KM_SLEEP);
        o = kmem_alloc(maxo * sizeof(*o), KM_SLEEP);
        mutex_lock(&rights_lock);
        if (rights_nsock > maxo) {
                mutex_unlock(&rights_lock);
                done = 0;               /* grew: again */
                goto out;
        }
        gen = rights_gen;
        for (struct sockrights *r = rights_all; r != NULL; r = r->sr_gnext) {
                unsigned int h = gc_node(n, &nn, r->sr_end->se_file);

                for (unsigned int i = 0; i < r->sr_n; i++)
                        if (is_sockfile(r->sr_f[i])) {
                                o[no].o_file = gc_node(n, &nn, r->sr_f[i]);
                                o[no].o_holder = h;
                                n[o[no].o_file].g_internal++;
                                no++;
                        }
        }
        mutex_unlock(&rights_lock);

        /* A connected socket() file holds its end's file. */
        mutex_lock(&local_lock);
        for (unsigned int i = 0, end = nn; i < end; i++) {
                struct vnode *vp = n[i].g_fp->f_vnode;

                if (vp->v_op == &local_ops &&
                    ((struct localsock *)vp->v_data)->ls_connection != NULL)
                        n[i].g_conn = ((struct localsock *)vp->v_data)->
                            ls_connection;
        }
        mutex_unlock(&local_lock);
        for (unsigned int i = 0; i < nn; i++) {
                if (n[i].g_conn == NULL)
                        continue;
                for (unsigned int j = 0; j < nn; j++)
                        if (n[j].g_fp == n[i].g_conn)
                                n[j].g_internal++;
        }
        for (unsigned int i = 0; i < nn; i++) {
                n[i].g_cand = n[i].g_fp->f_count == 1 + n[i].g_internal;
                n[i].g_live = !n[i].g_cand;
        }
        do {
                changed = 0;
                for (unsigned int k = 0; k < no; k++)
                        if (n[o[k].o_holder].g_live &&
                            !n[o[k].o_file].g_live) {
                                n[o[k].o_file].g_live = 1;
                                changed = 1;
                        }
                for (unsigned int i = 0; i < nn; i++) {
                        if (!n[i].g_live || n[i].g_conn == NULL)
                                continue;
                        for (unsigned int j = 0; j < nn; j++)
                                if (n[j].g_fp == n[i].g_conn &&
                                    !n[j].g_live) {
                                        n[j].g_live = 1;
                                        changed = 1;
                                }
                }
        } while (changed);
        for (unsigned int i = 0; i < nn; i++)
                if (!n[i].g_live && n[i].g_fp->f_vnode->v_op == &sock_ops)
                        ndead++;
        if (ndead == 0)
                goto out;

        /* The drop, if nothing was received meanwhile. */
        locked = kmem_alloc(ndead * sizeof(*locked), KM_SLEEP);
        mutex_lock(&rights_lock);
        if (rights_gen != gen) {
                mutex_unlock(&rights_lock);
                done = 0;
                goto out;
        }
        for (unsigned int i = 0; i < nn; i++) {
                struct sockpair *pair;
                unsigned int k;

                if (n[i].g_live || n[i].g_fp->f_vnode->v_op != &sock_ops)
                        continue;
                pair = sock_end(n[i].g_fp->f_vnode)->se_pair;
                for (k = 0; k < nl && locked[k] != pair; k++)
                        ;
                if (k < nl)
                        continue;
                if (!mutex_trylock(&pair->sp_lock)) {
                        done = 0;
                        break;
                }
                locked[nl++] = pair;
        }
        if (done) {
                for (unsigned int i = 0; i < nn; i++) {
                        struct sockend *end;
                        struct sockrights *r, *last;

                        if (n[i].g_live ||
                            n[i].g_fp->f_vnode->v_op != &sock_ops)
                                continue;
                        end = sock_end(n[i].g_fp->f_vnode);
                        if ((r = end->se_rights) == NULL)
                                continue;
                        end->se_rights = NULL;
                        end->se_nrights = 0;
                        for (last = r; ; last = last->sr_next) {
                                rights_unregister_locked(last);
                                if (last->sr_next == NULL)
                                        break;
                        }
                        last->sr_next = drop;
                        drop = r;
                }
        }
        for (unsigned int k = 0; k < nl; k++)
                mutex_unlock(&locked[k]->sp_lock);
        mutex_unlock(&rights_lock);
out:
        if (locked != NULL)
                kmem_free(locked, ndead * sizeof(*locked));
        rights_free(drop);              /* may come back: gc_again */
        for (unsigned int i = 0; i < nn; i++)
                frele(n[i].g_fp);
        kmem_free(n, maxn * sizeof(*n));
        kmem_free(o, maxo * sizeof(*o));
        return done;
}

/*
 * Drop what no one can reach. One collection at a time; a call made
 * during one (from its own drops) has it go round again.
 */
void
sock_gc(void)
{
        if (!mutex_trylock(&gc_lock)) {
                gc_again = 1;
                return;
        }
        for (int tries = 0; tries < 8; tries++) {
                gc_again = 0;
                if (gc_pass() && !gc_again)
                        break;
        }
        mutex_unlock(&gc_lock);
}

/* Whether the next byte to read carries descriptors. */
static int
at_rights(const struct sockend *end)
{
        return end->se_rights != NULL && end->se_rights->sr_at == end->se_out;
}

/*
 * The last close of an end: descriptors queued to it are dropped, as
 * nothing can read them now.
 */
static int
sock_close(struct vnode *vp, int flags __unused, struct cred *cr __unused)
{
        struct sockend *end = sock_end(vp);
        struct sockrights *r;

        mutex_lock(&end->se_pair->sp_lock);
        end->se_closed = 1;
        r = end->se_rights;
        end->se_rights = NULL;
        end->se_nrights = 0;
        rights_unregister(r);
        sock_wakeup(end->se_peer);
        mutex_unlock(&end->se_pair->sp_lock);
        rights_free(r);
        return 0;
}

static int
sock_inactive(struct vnode *vp, struct cred *cr __unused)
{
        struct sockend *end = sock_end(vp);
        struct sockpair *pair = end->se_pair;
        int last;

        if (end->se_owner.so_cred != NULL)
                crfree(end->se_owner.so_cred);
        rights_free(end->se_rights);    /* none, after sock_close */
        end->se_rights = NULL;
        vn_destroy(vp);
        mutex_lock(&pair->sp_lock);
        last = --pair->sp_refs == 0;
        mutex_unlock(&pair->sp_lock);
        if (last)
                kmem_free(pair, sizeof(*pair));
        return 0;
}

/*
 * One read, up to the urgent mark or to the next byte that carries
 * descriptors; those the read starts at go to *taken.
 */
static int
sock_read_once(struct sockend *end, struct uio *uio, int flags,
    struct sockrights **taken)
{
        struct sockrights *r;
        size_t n, pos;
        int error;

        if ((flags & MSG_OOB) != 0) {
                if (!end->se_urgent)
                        return EAGAIN;
                error = uiomove(&end->se_oob, 1, UIO_READ, uio);
                if (error == 0 && (flags & MSG_PEEK) == 0)
                        end->se_urgent = 0;
                return error;
        }
        while (end->se_count == 0) {
                if (end->se_peer->se_closed)
                        return 0;
                if ((error = sock_sleep(end, flags)) != 0)
                        return error;
        }
        pos = end->se_head;
        n = end->se_count;
        if (n > (size_t)uio->uio_resid)
                n = (size_t)uio->uio_resid;
        if (end->se_marked && end->se_before != 0 && n > end->se_before)
                n = end->se_before;
        for (r = end->se_rights; r != NULL; r = r->sr_next)
                if (r->sr_at > end->se_out) {
                        if (r->sr_at - end->se_out < n)
                                n = (size_t)(r->sr_at - end->se_out);
                        break;
                }
        ssize_t resid = uio->uio_resid;
        size_t first = SOCK_BUFSIZE - pos;

        if (first > n)
                first = n;
        error = uiomove(end->se_data + pos, first, UIO_READ, uio);
        if (error == 0 && n > first)
                error = uiomove(end->se_data, n - first, UIO_READ, uio);
        n = (size_t)(resid - uio->uio_resid);
        if (n != 0 && (flags & MSG_PEEK) == 0) {
                if (at_rights(end) && *taken == NULL) {
                        r = end->se_rights;
                        end->se_rights = r->sr_next;
                        end->se_nrights -= r->sr_n;
                        r->sr_next = NULL;
                        rights_unregister(r);
                        *taken = r;
                }
                end->se_out += n;
                end->se_head = (pos + n) % SOCK_BUFSIZE;
                end->se_count -= n;
                if (end->se_marked) {
                        if (end->se_before == 0)
                                end->se_marked = 0;
                        else
                                end->se_before -= n;
                }
                sock_wakeup(end->se_peer);
        }
        return error;
}

/*
 * A read; with MSG_WAITALL, more reads until the request is filled, or
 * the peer has closed, a signal came, or the urgent mark is reached
 * (what was read is then returned, as POSIX allows).
 */
static int
sock_read_data(struct sockend *end, struct uio *uio, int flags,
    struct sockrights **taken)
{
        ssize_t before;
        int error;

        do {
                before = uio->uio_resid;
                error = sock_read_once(end, uio, flags, taken);
        } while (error == 0 && (flags & MSG_WAITALL) != 0 &&
            (flags & (MSG_PEEK | MSG_OOB)) == 0 && uio->uio_resid > 0 &&
            uio->uio_resid < before && !(end->se_marked &&
            end->se_before == 0) && !at_rights(end));
        return error;
}

/*
 * A write; *give, if not NULL, rides with its first byte, and is NULL
 * once queued.
 */
static int
sock_write_data(struct sockend *end, struct uio *uio, int flags,
    struct sockrights **give)
{
        struct sockend *peer = end->se_peer;
        int error = 0;

        if (*give != NULL && peer->se_nrights + (*give)->sr_n > SOCK_INFLIGHT)
                return ETOOMANYREFS;

        while (uio->uio_resid > 0) {
                size_t pos, n;
                ssize_t resid;

                if (peer->se_closed)
                        return EPIPE;
                if ((flags & MSG_OOB) != 0) {
                        char byte;

                        if (uio->uio_resid != 1)
                                return EMSGSIZE;
                        if ((error = uiomove(&byte, 1, UIO_WRITE, uio)) != 0)
                                return error;
                        peer->se_oob = byte;
                        peer->se_urgent = peer->se_marked = 1;
                        peer->se_before = peer->se_count;
                        sock_wakeup(peer);
                        sockowner_signal(&peer->se_owner);
                        return 0;
                }
                if (peer->se_count == SOCK_BUFSIZE) {
                        if ((error = sock_sleep(end, flags)) != 0)
                                return error;
                        continue;
                }
                pos = (peer->se_head + peer->se_count) % SOCK_BUFSIZE;
                n = SOCK_BUFSIZE - peer->se_count;
                if (n > SOCK_BUFSIZE - pos)
                        n = SOCK_BUFSIZE - pos;
                if (n > (size_t)uio->uio_resid)
                        n = (size_t)uio->uio_resid;
                resid = uio->uio_resid;
                error = uiomove(peer->se_data + pos, n, UIO_WRITE, uio);
                n = (size_t)(resid - uio->uio_resid);
                if (n != 0) {
                        if (*give != NULL) {
                                struct sockrights **tail = &peer->se_rights;

                                while (*tail != NULL)
                                        tail = &(*tail)->sr_next;
                                (*give)->sr_at = peer->se_in;
                                *tail = *give;
                                rights_register(*give, peer);
                                peer->se_nrights += (*give)->sr_n;
                                *give = NULL;
                        }
                        peer->se_in += n;
                        peer->se_count += n;
                        sock_wakeup(peer);
                }
                if (error != 0)
                        break;
        }
        return error;
}

/*
 * A read or write; rights: the descriptors a read takes, or those a
 * write sends (NULL in *rights once sent).
 */
static int
sock_rw_rights(struct vnode *vp, struct uio *uio, int flags, enum uio_rw rw,
    struct sockrights **rights)
{
        struct sockend *end = sock_end(vp);
        ssize_t resid = uio->uio_resid;
        int error;

        if (resid == 0)
                return 0;
        mutex_lock(&end->se_pair->sp_lock);
        error = rw == UIO_READ ? sock_read_data(end, uio, flags, rights) :
            sock_write_data(end, uio, flags, rights);
        mutex_unlock(&end->se_pair->sp_lock);
        if (error == EPIPE && uio->uio_resid == resid &&
            (flags & MSG_NOSIGNAL) == 0) {
                struct proc *p = curproc;
                int s = spin_lock(&p->p_siglock);

                sigtolwp_locked(p, curlwp, SIGPIPE, NULL);
                spin_unlock(&p->p_siglock, s);
        }
        return error;
}

/* A read or write without descriptors: any read past are closed. */
static int
sock_rw(struct vnode *vp, struct uio *uio, int flags, enum uio_rw rw)
{
        struct sockrights *r = NULL;
        int error = sock_rw_rights(vp, uio, flags, rw, &r);

        rights_free(r);
        return error;
}

static int
sock_read(struct vnode *vp, struct uio *uio, int flags, struct cred *cr __unused)
{
        return sock_rw(vp, uio, (flags & IO_NONBLOCK) != 0 ? MSG_DONTWAIT : 0,
            UIO_READ);
}

static int
sock_write(struct vnode *vp, struct uio *uio, int flags, struct cred *cr __unused)
{
        return sock_rw(vp, uio, (flags & IO_NONBLOCK) != 0 ? MSG_DONTWAIT : 0,
            UIO_WRITE);
}

static int
sock_poll(struct vnode *vp, short events, short *out, struct pollhead **ph,
    struct cred *cr __unused)
{
        struct sockend *end = sock_end(vp);
        short ready = 0;

        mutex_lock(&end->se_pair->sp_lock);
        if (end->se_count != 0)
                ready |= POLLIN | POLLRDNORM;
        if (end->se_marked || end->se_urgent)
                ready |= POLLPRI;
        if (end->se_peer->se_closed)
                ready |= POLLHUP;
        else if (end->se_peer->se_count != SOCK_BUFSIZE)
                ready |= POLLOUT;
        mutex_unlock(&end->se_pair->sp_lock);
        *out = ready & (events | POLLHUP);
        *ph = &end->se_poll;
        return 0;
}

static const struct vnodeops sock_ops = {
        NULL, sock_close, sock_read, sock_write, spec_getattr, spec_setattr,
        spec_access, spec_lookup, spec_create, spec_name1, spec_link,
        spec_rename, spec_mkdir, spec_name1, spec_readdir, spec_symlink,
        spec_readlink, spec_fsync, sock_inactive, spec_putpage, spec_reclaim,
        spec_getpage, sock_poll, NULL, NULL, NULL
};

static int
sock_type(const uint64_t *args)
{
        int flags = SOCK_NONBLOCK | SOCK_CLOEXEC;

        if ((int)args[0] != AF_UNIX)
                return EAFNOSUPPORT;
        if (((int)args[1] & ~flags) != SOCK_STREAM)
                return EOPNOTSUPP;
        if ((int)args[2] != 0)
                return EPROTONOSUPPORT;
        return 0;
}

/* The calling process, as SO_PEERCRED gives it. */
static void
sock_cred_here(struct ucred *uc)
{
        uc->pid = curproc->p_pid;
        uc->uid = CRED()->cr_uid;
        uc->gid = CRED()->cr_gid;
}

/*
 * A new pair's ends each give the caller as their peer (socketpair's);
 * a connection's are set again before either end is published.
 */
static int
sock_make_pair(int status, struct file *files[2])
{
        struct sockpair *pair = kmem_zalloc(sizeof(*pair), KM_NOSLEEP);

        if (pair == NULL)
                return ENOMEM;
        mutex_init(&pair->sp_lock, "sockpair");
        pair->sp_refs = 2;
        for (int i = 0; i < 2; i++) {
                struct sockend *end = &pair->sp_end[i];

                end->se_pair = pair;
                end->se_peer = &pair->sp_end[1 - i];
                sock_cred_here(&end->se_peercred);
                sv_init(&end->se_wait, "socket");
                pollhead_init(&end->se_poll);
                specattr_init(&end->se_attr, 0600, CRED()->cr_uid,
                    CRED()->cr_gid, 0);
                vn_init(&end->se_vnode, NULL, VSOCK, &sock_ops, &end->se_attr);
                VN_HOLD(&end->se_vnode);
                files[i] = falloc(&end->se_vnode, FREAD | FWRITE | status);
                end->se_file = files[i];
        }
        return 0;
}

int
sys_socketpair(const uint64_t *args, uint64_t *rv)
{
        int type = (int)args[1], fds[2], error;
        struct file *files[2];

        if ((error = sock_type(args)) != 0)
                return error;
        if ((error = sock_make_pair((type & SOCK_NONBLOCK) != 0 ?
            FNONBLOCK : 0, files)) != 0)
                return error;
        error = fd_alloc_pair(curproc, files,
            (type & SOCK_CLOEXEC) != 0 ? FD_CLOEXEC : 0, fds);
        if (error != 0) {
                frele(files[0]);
                frele(files[1]);
                return error;
        }
        rv[0] = (uint64_t)fds[0];
        rv[1] = (uint64_t)fds[1];
        return 0;
}

static int
sock_sys_rw(const uint64_t *args, uint64_t *rv, enum uio_rw rw)
{
        struct file *fp = fd_get(curproc, (int)args[0]);
        struct vnode *vp;
        struct iovec iov = { (void *)(uintptr_t)args[1], (size_t)args[2] };
        struct uio uio = { .uio_iov = &iov, .uio_iovcnt = 1,
            .uio_segflg = UIO_USERSPACE, .uio_rw = rw, .uio_limit = UIO_NOLIMIT };
        int flags = (int)args[3], error;
        int valid = MSG_OOB | MSG_DONTWAIT |
            (rw == UIO_READ ? MSG_PEEK | MSG_WAITALL : MSG_NOSIGNAL);

        if (fp == NULL)
                return EBADF;
        vp = sock_resolve(fp->f_vnode);
        if (vp == NULL) {
                error = ENOTCONN;
        } else if (vp->v_op != &sock_ops) {
                error = ENOTSOCK;
        } else if ((flags & ~valid) != 0 || iov.iov_len > INT64_MAX) {
                error = EINVAL;
        } else {
                if ((fp->f_flag & FNONBLOCK) != 0)
                        flags |= MSG_DONTWAIT;
                uio.uio_resid = (ssize_t)iov.iov_len;
                uio_prefault(iov.iov_base, iov.iov_len, rw);
                error = sock_rw(vp, &uio, flags, rw);
                *rv = args[2] - (uint64_t)uio.uio_resid;
                if (*rv != 0)
                        error = 0;
        }
        frele(fp);
        return error;
}

/*
 * send, recv, and sendto and recvfrom (args[4] and [5]: the address and
 * its length, or where to put them). A local stream socket has one peer
 * and no address to give.
 */
static int
sock_sys_xfer(const uint64_t *args, uint64_t *rv, enum uio_rw rw, int named)
{
        uint64_t a[6] = { args[0], args[1], args[2], args[3],
            named ? args[4] : 0, named ? args[5] : 0 };
        struct file *fp;
        uint32_t none = 0;
        int error;

        if ((fp = tpi_file((int)args[0])) != NULL) {
                error = rw == UIO_WRITE ? tpisock_sendto(fp, a, rv) :
                    tpisock_recvfrom(fp, a, rv);
                frele(fp);
                return error;
        }
        if (rw == UIO_WRITE && a[4] != 0)
                return EISCONN;
        if ((error = sock_sys_rw(a, rv, rw)) == 0 && rw == UIO_READ &&
            a[4] != 0 && a[5] != 0)
                error = copyout(&none, (void *)(uintptr_t)a[5], sizeof(none));
        return error;
}

int
sys_send(const uint64_t *args, uint64_t *rv)
{
        return sock_sys_xfer(args, rv, UIO_WRITE, 0);
}

int
sys_recv(const uint64_t *args, uint64_t *rv)
{
        return sock_sys_xfer(args, rv, UIO_READ, 0);
}

int
sys_sendto(const uint64_t *args, uint64_t *rv)
{
        return sock_sys_xfer(args, rv, UIO_WRITE, 1);
}

int
sys_recvfrom(const uint64_t *args, uint64_t *rv)
{
        return sock_sys_xfer(args, rv, UIO_READ, 1);
}

#define IOV_MAX         1024

/* The control buffer's SCM_RIGHTS descriptors, held, in *rp. */
static int
rights_in(const struct msghdr *m, struct sockrights **rp)
{
        uint32_t len = m->msg_controllen;
        unsigned int n = 0, k = 0;
        struct sockrights *r = NULL;
        uint8_t *buf;
        size_t off;
        int error = 0;

        *rp = NULL;
        if (len == 0)
                return 0;
        if (len > CMSG_HDRLEN + SOCK_MAXRIGHTS * sizeof(int32_t) + 64)
                return ETOOMANYREFS;
        buf = kmem_alloc(len, KM_SLEEP);
        if ((error = copyin(m->msg_control, buf, len)) != 0)
                goto out;
        /* Count, then hold. */
        for (int pass = 0; pass < 2 && error == 0; pass++) {
                for (off = 0; off + CMSG_HDRLEN <= len;) {
                        struct cmsghdr c;

                        memcpy(&c, buf + off, sizeof(c));
                        if (c.cmsg_len < CMSG_HDRLEN || c.cmsg_len > len - off) {
                                error = EINVAL;
                                break;
                        }
                        if (c.cmsg_level != SOL_SOCKET ||
                            c.cmsg_type != SCM_RIGHTS) {
                                error = EINVAL;
                                break;
                        }
                        for (size_t i = CMSG_HDRLEN; i + sizeof(int32_t) <=
                            c.cmsg_len; i += sizeof(int32_t)) {
                                int32_t fd;

                                if (pass == 0) {
                                        n++;
                                        continue;
                                }
                                memcpy(&fd, buf + off + i, sizeof(fd));
                                if ((r->sr_f[k] = fd_get(curproc, fd)) ==
                                    NULL) {
                                        error = EBADF;
                                        break;
                                }
                                if (is_sockfile(r->sr_f[k]))
                                        r->sr_nsock++;
                                k++;
                        }
                        off += CMSG_ALIGN8(c.cmsg_len);
                }
                if (pass == 0 && error == 0) {
                        if (n == 0)
                                goto out;
                        if (n > SOCK_MAXRIGHTS) {
                                error = ETOOMANYREFS;
                                goto out;
                        }
                        r = kmem_zalloc(sizeof(*r) + n * sizeof(r->sr_f[0]),
                            KM_SLEEP);
                        r->sr_n = n;
                        *rp = r;
                }
        }
        if (error != 0) {
                rights_free(*rp);       /* those held so far */
                *rp = NULL;
        }
out:
        kmem_free(buf, len);
        return error;
}

/*
 * Received descriptors into the caller's table and control buffer:
 * those with no room in it, or no descriptor free, are closed and
 * MSG_CTRUNC set. The length used goes in *used.
 */
static int
rights_out(struct sockrights *r, const struct msghdr *m, int flags,
    uint32_t *used, int32_t *mflags)
{
        uint32_t room = m->msg_controllen;
        unsigned int fit = 0, got = 0;
        struct cmsghdr c = { 0 };
        int32_t *fds;
        int error = 0;

        *used = 0;
        if (room >= CMSG_HDRLEN)
                fit = (room - CMSG_HDRLEN) / sizeof(int32_t);
        if (fit > r->sr_n)
                fit = r->sr_n;
        fds = fit > 0 ? kmem_alloc(fit * sizeof(*fds), KM_SLEEP) : NULL;
        for (unsigned int i = 0; i < r->sr_n; i++) {
                int fd;

                if (i < fit && fd_alloc_flags(curproc, r->sr_f[i], 0,
                    (flags & MSG_CMSG_CLOEXEC) != 0 ? FD_CLOEXEC : 0,
                    &fd) == 0) {
                        fds[got++] = fd;
                        r->sr_f[i] = NULL;      /* the table has it */
                }
        }
        if (got < r->sr_n)
                *mflags |= MSG_CTRUNC;
        if (got > 0) {
                c.cmsg_len = (uint32_t)(CMSG_HDRLEN + got * sizeof(int32_t));
                c.cmsg_level = SOL_SOCKET;
                c.cmsg_type = SCM_RIGHTS;
                error = copyout(&c, m->msg_control, sizeof(c));
                if (error == 0)
                        error = copyout(fds, (uint8_t *)m->msg_control +
                            CMSG_HDRLEN, got * sizeof(int32_t));
                if (error != 0) {
                        for (unsigned int i = 0; i < got; i++)
                                (void)fd_close(curproc, fds[i]);
                } else {
                        *used = CMSG_ALIGN8(c.cmsg_len) <= room ?
                            (uint32_t)CMSG_ALIGN8(c.cmsg_len) : c.cmsg_len;
                }
        }
        if (fds != NULL)
                kmem_free(fds, fit * sizeof(*fds));
        rights_free(r);                 /* those not received */
        return error;
}

/*
 * sendmsg and recvmsg, (fd, struct msghdr *, flags). On a local stream
 * socket: gathered and scattered data, and descriptors (SCM_RIGHTS),
 * which need at least a byte to ride with and arrive with the read that
 * starts at it; a read stops before the next byte that has some. A
 * read() or recv() that reaches descriptors closes them. On a socket
 * over TPI: one piece of data, and no ancillary data (EOPNOTSUPP, as
 * the C library then gathers the pieces itself).
 */
static int
sock_sys_msg(const uint64_t *args, uint64_t *rv, enum uio_rw rw)
{
        struct msghdr *um = (struct msghdr *)(uintptr_t)args[1], m;
        int flags = (int)args[2], fd = (int)args[0], error;
        int valid = MSG_OOB | MSG_DONTWAIT | (rw == UIO_READ ?
            MSG_PEEK | MSG_WAITALL | MSG_CMSG_CLOEXEC : MSG_NOSIGNAL);
        struct sockrights *r = NULL;
        struct iovec *iov = NULL;
        struct uio uio = { .uio_segflg = UIO_USERSPACE, .uio_rw = rw,
            .uio_limit = UIO_NOLIMIT };
        struct file *fp;
        struct vnode *vp;
        size_t isize = 0;
        uint64_t total = 0;
        int32_t mflags = 0;
        uint32_t used = 0;

        if ((error = copyin(um, &m, sizeof(m))) != 0)
                return error;
        if (m.msg_iovlen < 0 || m.msg_iovlen > IOV_MAX)
                return EMSGSIZE;
        if ((fp = tpi_file(fd)) != NULL) {
                uint64_t a[6] = { (uint64_t)fd, 0, 0, (uint64_t)flags,
                    (uint64_t)(uintptr_t)m.msg_name, 0 };
                struct iovec one = { NULL, 0 };

                if (m.msg_iovlen > 1 || (rw == UIO_WRITE &&
                    m.msg_controllen != 0)) {
                        frele(fp);
                        return EOPNOTSUPP;
                }
                if (m.msg_iovlen == 1 && (error = copyin(m.msg_iov, &one,
                    sizeof(one))) != 0) {
                        frele(fp);
                        return error;
                }
                a[1] = (uint64_t)(uintptr_t)one.iov_base;
                a[2] = one.iov_len;
                if (rw == UIO_WRITE) {
                        a[5] = m.msg_namelen;
                        error = tpisock_sendto(fp, a, rv);
                } else {
                        if (m.msg_name != NULL)
                                a[5] = (uint64_t)(uintptr_t)&um->msg_namelen;
                        error = tpisock_recvfrom(fp, a, rv);
                        if (error == 0)
                                error = copyout(&used, &um->msg_controllen,
                                    sizeof(used));
                        if (error == 0)
                                error = copyout(&mflags, &um->msg_flags,
                                    sizeof(mflags));
                }
                frele(fp);
                return error;
        }
        if ((fp = fd_get(curproc, fd)) == NULL)
                return EBADF;
        vp = sock_resolve(fp->f_vnode);
        if (vp == NULL) {
                error = ENOTCONN;
                goto done;
        }
        if (vp->v_op != &sock_ops) {
                error = ENOTSOCK;
                goto done;
        }
        if ((flags & ~valid) != 0 || (rw == UIO_WRITE &&
            m.msg_name != NULL && m.msg_namelen != 0)) {
                error = (flags & ~valid) != 0 ? EINVAL : EISCONN;
                goto done;
        }
        if (m.msg_iovlen > 0) {
                isize = (size_t)m.msg_iovlen * sizeof(*iov);
                iov = kmem_alloc(isize, KM_SLEEP);
                if ((error = copyin(m.msg_iov, iov, isize)) != 0)
                        goto done;
                for (int i = 0; i < m.msg_iovlen; i++) {
                        if (iov[i].iov_len > (uint64_t)INT64_MAX - total) {
                                error = EINVAL;
                                goto done;
                        }
                        total += iov[i].iov_len;
                        uio_prefault(iov[i].iov_base, iov[i].iov_len, rw);
                }
        }
        uio.uio_iov = iov;
        uio.uio_iovcnt = m.msg_iovlen;
        uio.uio_resid = (ssize_t)total;
        if (rw == UIO_WRITE) {
                if ((error = rights_in(&m, &r)) != 0)
                        goto done;
                if (r != NULL && (total == 0 || (flags & MSG_OOB) != 0)) {
                        error = EINVAL;
                        goto done;
                }
        }
        if ((fp->f_flag & FNONBLOCK) != 0)
                flags |= MSG_DONTWAIT;
        error = sock_rw_rights(vp, &uio, flags, rw, &r);
        *rv = total - (uint64_t)uio.uio_resid;
        if (*rv != 0)
                error = 0;
        if (rw == UIO_READ && error == 0) {
                uint32_t none = 0;

                if (r != NULL) {
                        error = rights_out(r, &m, flags, &used, &mflags);
                        r = NULL;
                }
                if (error == 0)
                        error = copyout(&used, &um->msg_controllen,
                            sizeof(used));
                if (error == 0)
                        error = copyout(&mflags, &um->msg_flags,
                            sizeof(mflags));
                if (error == 0 && m.msg_name != NULL)
                        error = copyout(&none, &um->msg_namelen,
                            sizeof(none));
        }
done:
        rights_free(r);                 /* not sent, or not received */
        if (iov != NULL)
                kmem_free(iov, isize);
        frele(fp);
        return error;
}

int
sys_sendmsg(const uint64_t *args, uint64_t *rv)
{
        return sock_sys_msg(args, rv, UIO_WRITE);
}

int
sys_recvmsg(const uint64_t *args, uint64_t *rv)
{
        return sock_sys_msg(args, rv, UIO_READ);
}

/* getsockname and getpeername: (fd, addr, &len). */
static int
sock_sys_name(const uint64_t *args, int peer)
{
        struct file *fp = fd_get(curproc, (int)args[0]);
        struct vnode *vp;
        int error;

        if (fp == NULL)
                return EBADF;
        vp = fp->f_vnode;
        if (tpisock_is(vp)) {
                error = tpisock_name(vp, peer, args[1], args[2]);
        } else if (vp->v_op == &local_ops || vp->v_op == &sock_ops) {
                struct sockaddr_un addr = { .sun_family = AF_UNIX };
                uint32_t len = offsetof(struct sockaddr_un, sun_path);

                /* A local socket's own name, if bound; a peer's: none. */
                if (vp->v_op == &local_ops && !peer) {
                        struct localsock *local = vp->v_data;

                        mutex_lock(&local_lock);
                        if (local->ls_name != NULL) {
                                addr = local->ls_addr;
                                len += (uint32_t)strlen(addr.sun_path) + 1;
                        }
                        mutex_unlock(&local_lock);
                } else if (peer && vp->v_op == &local_ops &&
                    sock_resolve(vp) == NULL) {
                        frele(fp);
                        return ENOTCONN;
                }
                error = sockaddr_out(&addr, len, args[1], args[2]);
        } else {
                error = ENOTSOCK;
        }
        frele(fp);
        return error;
}

/* shutdown(fd, how): TPI sockets; a local socket's ends do not yet. */
int
sys_shutdown(const uint64_t *args, uint64_t *rv __unused)
{
        struct file *fp = fd_get(curproc, (int)args[0]);
        struct vnode *vp;
        int error;

        if (fp == NULL)
                return EBADF;
        vp = fp->f_vnode;
        if (tpisock_is(vp))
                error = tpisock_shutdown(vp, (int)args[1]);
        else if (vp->v_op == &local_ops || vp->v_op == &sock_ops)
                error = EOPNOTSUPP;
        else
                error = ENOTSOCK;
        frele(fp);
        return error;
}

/*
 * setsockopt(fd, level, name, value, length) and getsockopt(fd, level,
 * name, value, &length): a TPI socket's provider has its options. A
 * local socket reports what it is and its fixed buffer, and takes no
 * options.
 */
int
sys_setsockopt(const uint64_t *args, uint64_t *rv __unused)
{
        struct file *fp = fd_get(curproc, (int)args[0]);
        struct vnode *vp;
        int error;

        if (fp == NULL)
                return EBADF;
        vp = fp->f_vnode;
        if (tpisock_is(vp))
                error = tpisock_setsockopt(vp, (int)args[1], (int)args[2],
                    args[3], args[4]);
        else if (vp->v_op == &local_ops || vp->v_op == &sock_ops)
                error = ENOPROTOOPT;
        else
                error = ENOTSOCK;
        frele(fp);
        return error;
}

int
sys_getsockopt(const uint64_t *args, uint64_t *rv __unused)
{
        struct file *fp = fd_get(curproc, (int)args[0]);
        int level = (int)args[1], name = (int)args[2], error, v;
        struct vnode *vp;

        if (fp == NULL)
                return EBADF;
        vp = fp->f_vnode;
        if (tpisock_is(vp)) {
                error = tpisock_getsockopt(vp, level, name, args[3], args[4]);
                frele(fp);
                return error;
        }
        if (vp->v_op != &local_ops && vp->v_op != &sock_ops) {
                frele(fp);
                return ENOTSOCK;
        }
        error = 0;
        if (level != SOL_SOCKET) {
                error = ENOPROTOOPT;
        } else if (name == SO_TYPE) {
                v = SOCK_STREAM;
        } else if (name == SO_ERROR) {
                v = 0;
        } else if (name == SO_ACCEPTCONN) {
                v = 0;
                if (vp->v_op == &local_ops) {
                        struct localsock *local = vp->v_data;

                        mutex_lock(&local_lock);
                        v = local->ls_backlog != 0;
                        mutex_unlock(&local_lock);
                }
        } else if (name == SO_SNDBUF || name == SO_RCVBUF) {
                v = SOCK_BUFSIZE;
        } else if (name == SO_PEERCRED) {
                struct ucred uc;
                struct vnode *end = vp;

                if (vp->v_op == &local_ops) {
                        struct localsock *local = vp->v_data;

                        mutex_lock(&local_lock);
                        end = local->ls_connection != NULL ?
                            local->ls_connection->f_vnode : NULL;
                        mutex_unlock(&local_lock);
                }
                if (end == NULL) {
                        frele(fp);
                        return ENOTCONN;
                }
                uc = sock_end(end)->se_peercred;
                frele(fp);
                return sockopt_out(&uc, sizeof(uc), args[3], args[4]);
        } else {
                error = ENOPROTOOPT;
        }
        frele(fp);
        return error != 0 ? error : sockopt_out(&v, sizeof(v), args[3],
            args[4]);
}

int
sys_getsockname(const uint64_t *args, uint64_t *rv __unused)
{
        return sock_sys_name(args, 0);
}

int
sys_getpeername(const uint64_t *args, uint64_t *rv __unused)
{
        return sock_sys_name(args, 1);
}

int
sys_sockatmark(const uint64_t *args, uint64_t *rv)
{
        struct file *fp = fd_get(curproc, (int)args[0]);
        struct sockend *end;
        struct vnode *vp;

        if (fp == NULL)
                return EBADF;
        vp = sock_resolve(fp->f_vnode);
        if (vp == NULL || vp->v_op != &sock_ops) {
                frele(fp);
                return ENOTTY;
        }
        end = sock_end(vp);
        mutex_lock(&end->se_pair->sp_lock);
        *rv = end->se_marked && end->se_before == 0;
        mutex_unlock(&end->se_pair->sp_lock);
        frele(fp);
        return 0;
}

/* Local names are attached to filesystem vnodes, so rename and unlink
 * have the usual pathname semantics without rewriting socket state.
 */
static int
local_close(struct vnode *vp, int flags __unused, struct cred *cr __unused)
{
        struct localsock *local = vp->v_data;
        struct sockpending *pending;

        mutex_lock(&local_lock);
        if (local->ls_name != NULL) {
                struct localsock **link = &local_names;

                while (*link != local)
                        link = &(*link)->ls_next;
                *link = local->ls_next;
        }
        mutex_unlock(&local_lock);
        if (local->ls_name != NULL)
                VN_RELE(local->ls_name);
        if (local->ls_connection != NULL) {
                struct sockend *end = sock_end(local->ls_connection->f_vnode);

                mutex_lock(&end->se_pair->sp_lock);
                end->se_notify = NULL;
                mutex_unlock(&end->se_pair->sp_lock);
                frele(local->ls_connection);
        }
        while ((pending = local->ls_first) != NULL) {
                local->ls_first = pending->sk_next;
                frele(pending->sk_file);
                kmem_free(pending, sizeof(*pending));
        }
        return 0;
}

static int
local_inactive(struct vnode *vp, struct cred *cr __unused)
{
        struct localsock *local = vp->v_data;

        vn_destroy(vp);
        kmem_free(local, sizeof(*local));
        return 0;
}

static int
local_read(struct vnode *vp, struct uio *uio, int flags, struct cred *cr)
{
        struct vnode *endpoint = sock_resolve(vp);

        return endpoint != NULL ? sock_read(endpoint, uio, flags, cr) :
            ENOTCONN;
}

static int
local_write(struct vnode *vp, struct uio *uio, int flags, struct cred *cr)
{
        struct vnode *endpoint = sock_resolve(vp);

        return endpoint != NULL ? sock_write(endpoint, uio, flags, cr) :
            ENOTCONN;
}

static int
local_poll(struct vnode *vp, short events, short *out, struct pollhead **ph,
    struct cred *cr)
{
        struct localsock *local = vp->v_data;
        struct file *connection;

        mutex_lock(&local_lock);
        connection = local->ls_connection;
        *out = local->ls_first != NULL ? events & (POLLIN | POLLRDNORM) : 0;
        *ph = &local->ls_poll;
        mutex_unlock(&local_lock);
        if (connection != NULL) {
                struct pollhead *underlying;

                return sock_poll(connection->f_vnode, events, out, &underlying,
                    cr);
        }
        return 0;
}

static const struct vnodeops local_ops = {
        NULL, local_close, local_read, local_write, spec_getattr, spec_setattr,
        spec_access, spec_lookup, spec_create, spec_name1, spec_link,
        spec_rename, spec_mkdir, spec_name1, spec_readdir, spec_symlink,
        spec_readlink, spec_fsync, local_inactive, spec_putpage, spec_reclaim,
        spec_getpage, local_poll, NULL, NULL, NULL
};

int
sys_socket(const uint64_t *args, uint64_t *rv)
{
        struct localsock *local;
        struct file *fp;
        int type = (int)args[1], fd, error;

        if ((int)args[0] != AF_UNIX) {
                /* The other families' sockets are TPI providers' streams. */
                int base = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);

                error = tpisock_socket((int)args[0], base, (int)args[2],
                    (type & SOCK_NONBLOCK) != 0 ? FNONBLOCK : 0, &fp);
                if (error != 0)
                        return error;
                goto install;
        }
        if ((error = sock_type(args)) != 0)
                return error;
        local = kmem_zalloc(sizeof(*local), KM_NOSLEEP);
        if (local == NULL)
                return ENOMEM;
        pollhead_init(&local->ls_poll);
        sv_init(&local->ls_wait, "listen");
        local->ls_addr.sun_family = AF_UNIX;
        specattr_init(&local->ls_attr, 0600, CRED()->cr_uid, CRED()->cr_gid, 0);
        vn_init(&local->ls_vnode, NULL, VSOCK, &local_ops, &local->ls_attr);
        VN_HOLD(&local->ls_vnode);
        fp = falloc(&local->ls_vnode, FREAD | FWRITE |
            ((type & SOCK_NONBLOCK) != 0 ? FNONBLOCK : 0));
install:
        error = fd_alloc_flags(curproc, fp, 0,
            (type & SOCK_CLOEXEC) != 0 ? FD_CLOEXEC : 0, &fd);
        if (error != 0) {
                frele(fp);
                return error;
        }
        *rv = (uint64_t)fd;
        return 0;
}

static int
local_get(int fd, struct file **fpp, struct localsock **out)
{
        struct file *fp = fd_get(curproc, fd);
        int error;

        if (fp == NULL)
                return EBADF;
        if (fp->f_vnode->v_op == &local_ops) {
                *fpp = fp;
                *out = fp->f_vnode->v_data;
                return 0;
        }
        error = fp->f_vnode->v_op == &sock_ops ? EISCONN :
            tpisock_is(fp->f_vnode) ? EOPNOTSUPP : ENOTSOCK;
        frele(fp);
        return error;
}

static int
local_address(uint64_t address, uint64_t length, struct sockaddr_un *out)
{
        int error;

        if (length <= offsetof(struct sockaddr_un, sun_path) ||
            length > sizeof(*out))
                return EINVAL;
        memset(out, 0, sizeof(*out));
        error = copyin((const void *)(uintptr_t)address, out, (size_t)length);
        if (error != 0)
                return error;
        if (out->sun_family != AF_UNIX)
                return EAFNOSUPPORT;
        if (out->sun_path[0] == '\0')
                return EINVAL;
        for (size_t i = 0; i < sizeof(out->sun_path); i++)
                if (out->sun_path[i] == '\0')
                        return 0;
        return ENAMETOOLONG;
}

int
sys_bind(const uint64_t *args, uint64_t *rv __unused)
{
        struct sockaddr_un addr;
        struct localsock *local;
        struct file *fp;
        int error;

        if ((fp = tpi_file((int)args[0])) != NULL) {
                error = tpisock_bind(fp->f_vnode, args[1], args[2]);
                frele(fp);
                return error;
        }
        if ((error = local_get((int)args[0], &fp, &local)) != 0)
                return error;
        if ((error = local_address(args[1], args[2], &addr)) == 0) {
                mutex_lock(&local_lock);
                if (local->ls_name != NULL || local->ls_connection != NULL) {
                        error = EINVAL;
                } else {
                        error = vn_mksock(addr.sun_path, &local->ls_name);
                        if (error == EEXIST)
                                error = EADDRINUSE;
                        if (error == 0) {
                                local->ls_addr = addr;
                                local->ls_next = local_names;
                                local_names = local;
                        }
                }
                mutex_unlock(&local_lock);
        }
        frele(fp);
        return error;
}

int
sys_listen(const uint64_t *args, uint64_t *rv __unused)
{
        struct localsock *local;
        struct file *fp;
        int backlog = (int)args[1], error;

        if ((fp = tpi_file((int)args[0])) != NULL) {
                error = tpisock_listen(fp->f_vnode, backlog);
                frele(fp);
                return error;
        }
        if ((error = local_get((int)args[0], &fp, &local)) != 0)
                return error;
        mutex_lock(&local_lock);
        if (local->ls_name == NULL || local->ls_connection != NULL)
                error = EINVAL;
        else {
                local->ls_backlog = backlog < 1 ? 1 : backlog > 4096 ? 4096 :
                    (unsigned int)backlog;
                sock_cred_here(&local->ls_cred);
        }
        mutex_unlock(&local_lock);
        frele(fp);
        return error;
}

static int
local_connect(struct localsock *client, struct vnode *name)
{
        struct sockpending *pending;
        struct localsock *server;
        struct file *files[2];
        int error;

        if (client->ls_connection != NULL)
                return EISCONN;
        if (client->ls_backlog != 0)
                return EINVAL;
        for (server = local_names; server != NULL; server = server->ls_next)
                if (server->ls_name == name)
                        break;
        if (server == NULL || server->ls_backlog == 0 ||
            server->ls_pending >= server->ls_backlog)
                return ECONNREFUSED;
        pending = kmem_zalloc(sizeof(*pending), KM_NOSLEEP);
        if (pending == NULL)
                return ENOMEM;
        error = sock_make_pair(0, files);
        if (error != 0) {
                kmem_free(pending, sizeof(*pending));
                return error;
        }
        /* The client's peer is the listener; the accepted end's, the client. */
        sock_end(files[0]->f_vnode)->se_peercred = server->ls_cred;
        client->ls_connection = files[0];
        sock_end(files[0]->f_vnode)->se_notify = &client->ls_poll;
        pending->sk_file = files[1];
        pending->sk_addr = client->ls_addr;
        if (server->ls_last == NULL)
                server->ls_first = pending;
        else
                server->ls_last->sk_next = pending;
        server->ls_last = pending;
        server->ls_pending++;
        pollwakeup(&client->ls_poll);
        pollwakeup(&server->ls_poll);
        sv_broadcast(&server->ls_wait);
        return 0;
}

int
sys_connect(const uint64_t *args, uint64_t *rv __unused)
{
        struct sockaddr_un addr;
        struct localsock *client;
        struct vnode *name;
        struct file *fp;
        int error;

        if ((fp = tpi_file((int)args[0])) != NULL) {
                error = tpisock_connect(fp, args[1], args[2]);
                frele(fp);
                return error;
        }
        if ((error = local_get((int)args[0], &fp, &client)) != 0)
                return error;
        if ((error = local_address(args[1], args[2], &addr)) == 0 &&
            (error = lookupname(addr.sun_path, FOLLOW, &name)) == 0) {
                if (name->v_type != VSOCK) {
                        error = ECONNREFUSED;
                } else if ((error = VOP_ACCESS(name, VWRITE, CRED())) == 0) {
                        mutex_lock(&local_lock);
                        error = local_connect(client, name);
                        mutex_unlock(&local_lock);
                }
                VN_RELE(name);
        }
        frele(fp);
        return error;
}

/* local_lock held, and both endpoints remain unpublished on failure. */
static int
local_accept(struct localsock *server, int flags, uint64_t addr,
    uint64_t size, int *fd)
{
        struct sockpending *pending = server->ls_first;
        int error;

        if (addr != 0) {
                uint32_t room, length = offsetof(struct sockaddr_un, sun_path);

                error = copyin((const void *)(uintptr_t)size, &room,
                    sizeof(room));
                if (error != 0)
                        return error;
                if (pending->sk_addr.sun_path[0] != '\0')
                        length += (uint32_t)strlen(pending->sk_addr.sun_path) + 1;
                if (room > length)
                        room = length;
                error = copyout(&pending->sk_addr, (void *)(uintptr_t)addr, room);
                if (error == 0)
                        error = copyout(&length, (void *)(uintptr_t)size,
                            sizeof(length));
                if (error != 0)
                        return error;
        }
        pending->sk_file->f_flag = FREAD | FWRITE |
            ((flags & SOCK_NONBLOCK) != 0 ? FNONBLOCK : 0);
        crfree(pending->sk_file->f_cred);
        pending->sk_file->f_cred = CRED();
        crhold(pending->sk_file->f_cred);
        error = fd_alloc_flags(curproc, pending->sk_file, 0,
            (flags & SOCK_CLOEXEC) != 0 ? FD_CLOEXEC : 0, fd);
        if (error != 0)
                return error;
        server->ls_first = pending->sk_next;
        if (server->ls_first == NULL)
                server->ls_last = NULL;
        server->ls_pending--;
        kmem_free(pending, sizeof(*pending));
        return 0;
}

int
sys_accept(const uint64_t *args, uint64_t *rv)
{
        struct localsock *server;
        struct file *fp;
        int flags = (int)args[3], fd, error;

        if ((flags & ~(SOCK_CLOEXEC | SOCK_NONBLOCK)) != 0)
                return EINVAL;
        if ((fp = tpi_file((int)args[0])) != NULL) {
                error = tpisock_accept(fp, args, rv);
                frele(fp);
                return error;
        }
        if ((error = local_get((int)args[0], &fp, &server)) != 0)
                return error;
        mutex_lock(&local_lock);
        if (server->ls_backlog == 0)
                error = EINVAL;
        while (error == 0 && server->ls_first == NULL) {
                int action;

                if ((fp->f_flag & FNONBLOCK) != 0) {
                        error = EAGAIN;
                        break;
                }
                action = sv_wait_mutex_sig(&server->ls_wait, &local_lock) != 0 ?
                    sig_sleep_check() : 0;
                mutex_lock(&local_lock);
                if (action != 0)
                        error = action == 2 ? ERESTART : sig_restart(EINTR);
        }
        if (error == 0)
                error = local_accept(server, flags, args[1], args[2], &fd);
        mutex_unlock(&local_lock);
        frele(fp);
        if (error == 0)
                *rv = (uint64_t)fd;
        return error;
}
