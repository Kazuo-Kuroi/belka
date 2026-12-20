/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-19
 * SPDX-License-Identifier: MIT
 */

/*
 * lofs mount operations and the node hash. See lofs.h.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/spinlock.h>
#include <sys/statvfs.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/vfs.h>
#include <sys/vnode.h>

#include "fs/lofs/lofs.h"

/* How far up the tree a loop check climbs before it gives up. */
#define LOFS_MAXCLIMB   1024

static int lofs_mount(struct vfs *, const void *, struct cred *);
static int lofs_unmount(struct vfs *, struct cred *);
static int lofs_root(struct vfs *, struct vnode **);
static int lofs_statvfs(struct vfs *, struct statvfs *);
static int lofs_sync(struct vfs *, struct cred *);

const struct vfsops lofs_vfsops = {
        lofs_mount, lofs_unmount, lofs_root, lofs_statvfs, lofs_sync
};

static unsigned int
lofs_hash(const struct vnode *real)
{
        return (unsigned int)(((uintptr_t)real >> 7) % LOFS_NHASH);
}

/*
 * The lofs vnode of lm standing for real, held, in *vpp; real is held
 * by the caller, who gives up that reference. A node that lofs does not
 * wrap (see lofs.h) is returned as it is.
 */
int
lofs_node(struct lmount *lm, struct vnode *real, struct vnode **vpp)
{
        struct lnode **head, *ln;
        struct vnode *vp;

        if (real->v_type != VDIR && real->v_type != VREG &&
            real->v_type != VLNK) {
                *vpp = real;
                return 0;
        }
        head = &lm->lm_hash[lofs_hash(real)];
        mutex_lock(&lm->lm_lock);
        for (ln = *head; ln != NULL; ln = ln->ln_next) {
                if (ln->ln_real == real)
                        break;
        }
        if (ln != NULL) {
                /* lofs_inactive sees this reference and keeps the node. */
                VN_HOLD(ln->ln_vnode);
                mutex_unlock(&lm->lm_lock);
                VN_RELE(real);
                *vpp = ln->ln_vnode;
                return 0;
        }
        ln = kmem_alloc(sizeof(*ln), KM_SLEEP);
        vp = vn_alloc(lm->lm_vfs, real->v_type, &lofs_vnodeops, ln);
        vp->v_rdev = real->v_rdev;
        ln->ln_vnode = vp;
        ln->ln_real = real;             /* keeps the caller's reference */
        ln->ln_next = *head;
        *head = ln;
        lm->lm_nnodes++;
        mutex_unlock(&lm->lm_lock);
        *vpp = vp;
        return 0;
}

/*
 * Take ln out of the hash if its vnode is unreferenced; lm_lock is
 * held. Returns whether it was.
 */
static int
lofs_unhash(struct lmount *lm, struct lnode *ln)
{
        struct lnode **lp;

        if (ln->ln_vnode->v_count != 0)
                return 0;
        for (lp = &lm->lm_hash[lofs_hash(ln->ln_real)]; *lp != NULL;
            lp = &(*lp)->ln_next) {
                if (*lp == ln) {
                        *lp = ln->ln_next;
                        lm->lm_nnodes--;
                        return 1;
                }
        }
        panic("lofs: node %p is not in its hash", (void *)ln);
}

/*
 * VOP_INACTIVE and VOP_RECLAIM: tear the node down unless lofs_node()
 * found it meanwhile. Returns 0 if it is gone.
 */
int
lofs_node_free(struct vnode *vp, int nowait)
{
        struct lmount *lm = VFSTOLM(vp->v_vfsp);
        struct lnode *ln = VTOLN(vp);

        if (nowait) {
                if (!mutex_trylock(&lm->lm_lock))
                        return EBUSY;
        } else {
                mutex_lock(&lm->lm_lock);
        }
        if (!lofs_unhash(lm, ln)) {
                mutex_unlock(&lm->lm_lock);
                return EBUSY;
        }
        mutex_unlock(&lm->lm_lock);
        VN_RELE(ln->ln_real);
        kmem_free(ln, sizeof(*ln));
        return 0;
}

/*
 * Whether vp, or a directory above it, is src or shows it (vn_realvp),
 * climbing through ".." and out of mounted file systems to the system
 * root. For each lofs vnode on the way, also climb from the directory
 * it shows (once: real is set for that climb), since that is where the
 * name really is. vfs_mutex is held, so vfs_vnodecovered stays put.
 */
static int
lofs_descends(struct vnode *vp, struct vnode *src, int real)
{
        struct vnode *up;
        int found = 0;

        VN_HOLD(vp);
        for (int steps = 0; steps < LOFS_MAXCLIMB; steps++) {
                if (vn_realvp(vp) == src || (!real &&
                    vp->v_op == &lofs_vnodeops &&
                    lofs_descends(vn_realvp(vp), src, 1))) {
                        found = 1;
                        break;
                }
                if (vp == rootdir)
                        break;
                if ((vp->v_flag & VROOT) != 0) {
                        if ((up = vp->v_vfsp->vfs_vnodecovered) == NULL)
                                break;
                        VN_HOLD(up);
                } else if (VOP_LOOKUP(vp, "..", &up, kcred) != 0) {
                        break;
                } else if (up == vp) {
                        VN_RELE(up);
                        break;
                }
                VN_RELE(vp);
                vp = up;
        }
        VN_RELE(vp);
        return found;
}

/*
 * Show the directory la_vp at the covered vnode. ELOOP if the mount
 * point is that directory or below it: the mount would show itself.
 */
static int
lofs_mount(struct vfs *vfsp, const void *data, struct cred *cr __unused)
{
        const struct lofs_args *la = data;
        struct vnode *covered = vfsp->vfs_vnodecovered;
        struct vnode *real, *root;
        struct lmount *lm;
        size_t len;
        int s;

        if (la == NULL || la->la_vp == NULL || covered == NULL)
                return EINVAL;
        real = vn_realvp(la->la_vp);
        if (real->v_type != VDIR)
                return ENOTDIR;
        if (real->v_vfsp == NULL)
                return EINVAL;
        if (lofs_descends(covered, real, 0))
                return ELOOP;

        lm = kmem_zalloc(sizeof(*lm), KM_SLEEP);
        mutex_init(&lm->lm_lock, "lofs");
        lm->lm_vfs = vfsp;
        vfsp->vfs_data = lm;
        VN_HOLD(real);
        (void)lofs_node(lm, real, &root);       /* the mount's reference */
        s = spin_lock(&root->v_lock);
        root->v_flag |= VROOT;
        spin_unlock(&root->v_lock, s);
        lm->lm_root = root;

        vfsp->vfs_under = real->v_vfsp;
        vfsp->vfs_bsize = real->v_vfsp->vfs_bsize;
        vfsp->vfs_flag |= VFS_NODNLC;
        /* A read-only file system, or loopback view of one, stays so. */
        if (la->la_rdonly || (real->v_vfsp->vfs_flag & VFS_RDONLY) != 0 ||
            (la->la_vp->v_vfsp->vfs_flag & VFS_RDONLY) != 0)
                vfsp->vfs_flag |= VFS_RDONLY;
        if (((real->v_vfsp->vfs_flag | la->la_vp->v_vfsp->vfs_flag) &
            VFS_NOSUID) != 0)
                vfsp->vfs_flag |= VFS_NOSUID;
        if (la->la_path != NULL) {
                len = strlen(la->la_path) + 1;
                vfsp->vfs_resource = kmem_alloc(len, KM_SLEEP);
                memcpy(vfsp->vfs_resource, la->la_path, len);
        }
        return 0;
}

/*
 * Refuse while any vnode but the root is in use, or the root has
 * references beyond the mount's own; otherwise let go of everything.
 */
static int
lofs_unmount(struct vfs *vfsp, struct cred *cr __unused)
{
        struct lmount *lm = VFSTOLM(vfsp);
        struct vnode *root = lm->lm_root;
        struct lnode *ln = VTOLN(root);
        struct vnode *real = ln->ln_real;

        mutex_lock(&lm->lm_lock);
        if (lm->lm_nnodes != 1 || root->v_count != 1 ||
            (root->v_flag & VINACT) != 0) {
                mutex_unlock(&lm->lm_lock);
                return EBUSY;
        }
        lm->lm_hash[lofs_hash(real)] = NULL;
        lm->lm_nnodes = 0;
        mutex_unlock(&lm->lm_lock);
        vn_gone(root);
        VN_RELE(real);
        kmem_free(ln, sizeof(*ln));
        kmem_free(lm, sizeof(*lm));
        vfsp->vfs_data = NULL;
        vfsp->vfs_under = NULL;
        return 0;
}

static int
lofs_root(struct vfs *vfsp, struct vnode **vpp)
{
        *vpp = VFSTOLM(vfsp)->lm_root;
        VN_HOLD(*vpp);
        return 0;
}

/* The statistics of the file system underneath, as this mount's. */
static int
lofs_statvfs(struct vfs *vfsp, struct statvfs *sp)
{
        int error;

        if ((error = vfs_statvfs(vfsp->vfs_under, sp)) != 0)
                return error;
        sp->f_fsid = vfsp->vfs_fsid;
        memset(sp->f_basetype, 0, sizeof(sp->f_basetype));
        memcpy(sp->f_basetype, "lofs", 5);
        return 0;
}

/* The file system underneath writes its own files back. */
static int
lofs_sync(struct vfs *vfsp __unused, struct cred *cr __unused)
{
        return 0;
}
