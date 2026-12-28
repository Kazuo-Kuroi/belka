/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * Process descriptors: pidfd_open(pid, flags), pidfd_send_signal(fd,
 * sig, info, flags) and pidfd_getpid(fd), as Linux has them.
 *
 * A descriptor names one process for as long as it is open, whatever
 * becomes of its process id: it is readable (POLLIN) once the process
 * has exited, so poll and epoll can wait for a child's exit along with
 * everything else, and it signals that process or none (ESRCH), never
 * another that took the id after it was reaped.
 *
 * Every descriptor for a process shares one struct prochandle with it,
 * made by the first pidfd_open. The process holds a reference until it
 * is freed (proc_free, after it is reaped), each descriptor's vnode one
 * until its last close; the last frees it. hd_proc, under proctree_lock,
 * is the process until it is freed and then NULL; hd_exited is set when
 * it becomes a zombie (proc_exit) and never cleared.
 *
 * Other parts of the kernel that must name a process past its exit
 * hold its handle too (proc_handle_hold, proc_handle_signal): a message
 * queue's notification does.
 *
 * Waiting for the process stays wait's, by its id: for a child, which
 * only its parent can reap, the id cannot be reused while a descriptor
 * says it has not been waited for.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/kmem.h>
#include <sys/pidfd.h>
#include <sys/poll.h>
#include <sys/proc.h>
#include <sys/signal.h>
#include <sys/specvn.h>
#include <sys/sysent.h>
#include <sys/systm.h>
#include <sys/vnode.h>

#include <machine/atomic.h>


struct prochandle {
        volatile uint32_t hd_refs;      /* the process's, each vnode's */
        pid_t           hd_pid;
        volatile int    hd_exited;      /* a zombie, or freed */
        struct proc     *hd_proc;       /* NULL once freed, proctree_lock */
        struct pollhead hd_poll;
};

struct pidfdnode {
        struct specattr pn_attr;        /* first: the spec operations' v_data */
        struct vnode    pn_vnode;
        struct prochandle *pn_hd;
};

static const struct vnodeops pidfd_ops;

static void
hd_rele(struct prochandle *hd)
{
        if (atomic_dec_32_nv(&hd->hd_refs) == 0)
                kmem_free(hd, sizeof(*hd));
}

/* Mark hd's process gone (exited or freed) and wake its pollers. */
static void
hd_exited(struct prochandle *hd)
{
        __atomic_store_n(&hd->hd_exited, 1, __ATOMIC_RELEASE);
        pollwakeup(&hd->hd_poll);
}

/* p has become a zombie. proctree_lock is held. */
void
pidfd_exit(struct proc *p)
{
        if (p->p_handle != NULL)
                hd_exited(p->p_handle);
}

/* p, reaped and unlinked, is being freed: its descriptors name nothing. */
void
pidfd_free(struct proc *p)
{
        struct prochandle *hd = p->p_handle;

        if (hd == NULL)
                return;
        mutex_lock(&proctree_lock);
        hd->hd_proc = NULL;
        p->p_handle = NULL;
        mutex_unlock(&proctree_lock);
        hd_exited(hd);
        hd_rele(hd);
}

/*
 * p's handle, made if it has none, with a reference for the caller.
 * proctree_lock is held; fresh is a zeroed handle to use if one must be
 * made, set to NULL if it was.
 */
static struct prochandle *
hd_get_locked(struct proc *p, struct prochandle **fresh)
{
        struct prochandle *hd;

        if ((hd = p->p_handle) == NULL) {
                hd = *fresh;
                *fresh = NULL;
                hd->hd_refs = 1;        /* the process's */
                hd->hd_pid = p->p_pid;
                hd->hd_proc = p;
                hd->hd_exited = p->p_stat == SZOMB;
                pollhead_init(&hd->hd_poll);
                p->p_handle = hd;
        }
        (void)atomic_inc_32_nv(&hd->hd_refs);
        return hd;
}

/* The calling process's handle, held for the caller. */
struct prochandle *
proc_handle_hold(void)
{
        struct prochandle *hd, *fresh = kmem_zalloc(sizeof(*fresh), KM_SLEEP);

        mutex_lock(&proctree_lock);
        hd = hd_get_locked(curproc, &fresh);
        mutex_unlock(&proctree_lock);
        if (fresh != NULL)
                kmem_free(fresh, sizeof(*fresh));
        return hd;
}

void
proc_handle_rele(struct prochandle *hd)
{
        hd_rele(hd);
}

/* Whether hd's process has exited (or been freed). */
int
proc_handle_exited(const struct prochandle *hd)
{
        return __atomic_load_n(&hd->hd_exited, __ATOMIC_ACQUIRE);
}

/* Send sig, from the kernel, to hd's process if it has not exited. */
void
proc_handle_signal(struct prochandle *hd, int sig, const siginfo_t *si)
{
        mutex_lock(&proctree_lock);
        if (hd->hd_proc != NULL && hd->hd_proc->p_stat != SZOMB)
                (void)sigtoproc(hd->hd_proc, sig, si);
        mutex_unlock(&proctree_lock);
}

/* The handle behind fd's file (held by the file), or NULL. */
static struct prochandle *
pidfd_of(struct file *fp)
{
        if (fp->f_vnode->v_op != &pidfd_ops)
                return NULL;
        return ((struct pidfdnode *)fp->f_vnode->v_data)->pn_hd;
}

static int
pidfd_close(struct vnode *vp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
pidfd_rw(struct vnode *vp __unused, struct uio *uio __unused,
    int flags __unused, struct cred *cr __unused)
{
        return EINVAL;
}

static int
pidfd_poll(struct vnode *vp, short events, short *reventsp,
    struct pollhead **phpp, struct cred *cr __unused)
{
        struct prochandle *hd = ((struct pidfdnode *)vp->v_data)->pn_hd;

        *reventsp = __atomic_load_n(&hd->hd_exited, __ATOMIC_ACQUIRE) ?
            events & (POLLIN | POLLRDNORM) : 0;
        *phpp = &hd->hd_poll;
        return 0;
}

static int
pidfd_inactive(struct vnode *vp, struct cred *cr __unused)
{
        struct pidfdnode *pn = vp->v_data;

        hd_rele(pn->pn_hd);
        vn_destroy(vp);
        kmem_free(pn, sizeof(*pn));
        return 0;
}

static const struct vnodeops pidfd_ops = {
        NULL, pidfd_close, pidfd_rw, pidfd_rw, spec_getattr, spec_setattr,
        spec_access, spec_lookup, spec_create, spec_name1, spec_link,
        spec_rename, spec_mkdir, spec_name1, spec_readdir, spec_symlink,
        spec_readlink, spec_fsync, pidfd_inactive, spec_putpage,
        spec_reclaim, spec_getpage, pidfd_poll, NULL, NULL, NULL
};

/*
 * pidfd_open(pid, flags): a descriptor for process pid, close-on-exec;
 * PIDFD_NONBLOCK its only flag. Any process but a system one, a zombie
 * among them (readable at once); ESRCH for one there is not.
 */
int
sys_pidfd_open(const uint64_t *args, uint64_t *rv)
{
        pid_t pid = (pid_t)args[0];
        unsigned int flags = (unsigned int)args[1];
        struct prochandle *hd, *fresh;
        struct pidfdnode *pn;
        struct proc *p;
        struct file *fp;
        int fd, error;

        if ((flags & ~(unsigned int)PIDFD_NONBLOCK) != 0 || pid <= 0)
                return EINVAL;
        fresh = kmem_zalloc(sizeof(*fresh), KM_SLEEP);
        mutex_lock(&proctree_lock);
        p = proc_find_locked(pid);
        if (p == NULL || p->p_stat == SIDL || (p->p_flags & P_SYSTEM) != 0) {
                mutex_unlock(&proctree_lock);
                kmem_free(fresh, sizeof(*fresh));
                return ESRCH;
        }
        hd = hd_get_locked(p, &fresh);          /* the vnode's reference */
        mutex_unlock(&proctree_lock);
        if (fresh != NULL)
                kmem_free(fresh, sizeof(*fresh));

        pn = kmem_zalloc(sizeof(*pn), KM_SLEEP);
        pn->pn_hd = hd;
        specattr_init(&pn->pn_attr, 0600, CRED()->cr_uid, CRED()->cr_gid, 0);
        vn_init(&pn->pn_vnode, NULL, VNON, &pidfd_ops, pn);
        VN_HOLD(&pn->pn_vnode);
        fp = falloc(&pn->pn_vnode,
            FREAD | ((flags & PIDFD_NONBLOCK) != 0 ? FNONBLOCK : 0));
        if ((error = fd_alloc_flags(curproc, fp, 0, FD_CLOEXEC, &fd)) != 0) {
                frele(fp);
                return error;
        }
        rv[0] = (uint64_t)fd;
        return 0;
}

/*
 * pidfd_send_signal(fd, sig, info, flags): kill(), to the process fd
 * names, with kill's permission; ESRCH once it has exited. info must be
 * NULL (a signal from the caller, as kill sends) and flags 0.
 */
int
sys_pidfd_send_signal(const uint64_t *args, uint64_t *rv __unused)
{
        int sig = (int)args[1];
        struct prochandle *hd;
        struct file *fp;
        siginfo_t si;
        int error;

        if (sig < 0 || sig > MAXSIG || args[2] != 0 || args[3] != 0)
                return EINVAL;
        if ((fp = fd_get(curproc, (int)args[0])) == NULL)
                return EBADF;
        if ((hd = pidfd_of(fp)) == NULL) {
                frele(fp);
                return EBADF;
        }
        memset(&si, 0, sizeof(si));
        si.si_signo = sig;
        si.si_code = SI_USER;
        si.si_pid = curproc->p_pid;
        si.si_uid = (int32_t)CRED()->cr_ruid;
        mutex_lock(&proctree_lock);
        error = kill_proc_locked(hd->hd_proc, sig, &si);
        mutex_unlock(&proctree_lock);
        frele(fp);
        return error;
}

/* pidfd_getpid(fd): the process's id, or ESRCH once it is reaped. */
int
sys_pidfd_getpid(const uint64_t *args, uint64_t *rv)
{
        struct prochandle *hd;
        struct file *fp;
        int error = 0;

        if ((fp = fd_get(curproc, (int)args[0])) == NULL)
                return EBADF;
        if ((hd = pidfd_of(fp)) == NULL) {
                error = EBADF;
        } else {
                mutex_lock(&proctree_lock);
                if (hd->hd_proc == NULL)
                        error = ESRCH;
                else
                        rv[0] = (uint64_t)hd->hd_pid;
                mutex_unlock(&proctree_lock);
        }
        frele(fp);
        return error;
}
