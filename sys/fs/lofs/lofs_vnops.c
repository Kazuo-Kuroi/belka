/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-19
 * SPDX-License-Identifier: MIT
 */

/*
 * lofs vnode operations: each passes to the vnode underneath. See
 * lofs.h.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/dnlc.h>
#include <sys/errno.h>
#include <sys/file.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vfs.h>
#include <sys/vnode.h>

#include "fs/lofs/lofs.h"

#define REALVP(vp)      (VTOLN(vp)->ln_real)

static int
lofs_rdonly(const struct vnode *vp)
{
        return (vp->v_vfsp->vfs_flag & VFS_RDONLY) != 0;
}

static int
is_dots(const char *nm)
{
        return strcmp(nm, ".") == 0 || strcmp(nm, "..") == 0;
}

struct vnode *
vn_realvp(struct vnode *vp)
{
        return vp->v_op == &lofs_vnodeops ? REALVP(vp) : vp;
}

/*
 * The vnodes lofs wraps (directories, files and links) never trade
 * themselves for another on open, as a device clone might; if one did,
 * the open file would hold the vnode it was given.
 */
static int
lofs_open(struct vnode **vpp, int flags, struct cred *cr)
{
        struct vnode *real = REALVP(*vpp), *vp;
        int error;

        if ((flags & FWRITE) != 0 && lofs_rdonly(*vpp))
                return EROFS;
        VN_HOLD(real);
        vp = real;
        if ((error = VOP_OPEN(&vp, flags, cr)) != 0) {
                VN_RELE(vp);
                return error;
        }
        if (vp != real) {
                VN_RELE(*vpp);
                *vpp = vp;
                return 0;
        }
        VN_RELE(vp);
        return 0;
}

static int
lofs_close(struct vnode *vp, int flags, struct cred *cr)
{
        return VOP_CLOSE(REALVP(vp), flags, cr);
}

static int
lofs_read(struct vnode *vp, struct uio *uio, int ioflag, struct cred *cr)
{
        return VOP_READ(REALVP(vp), uio, ioflag, cr);
}

static int
lofs_write(struct vnode *vp, struct uio *uio, int ioflag, struct cred *cr)
{
        if (lofs_rdonly(vp))
                return EROFS;
        return VOP_WRITE(REALVP(vp), uio, ioflag, cr);
}

/* The file's own attributes, but in this mount (st_dev). */
static int
lofs_getattr(struct vnode *vp, struct vattr *va, struct cred *cr)
{
        int error;

        if ((error = VOP_GETATTR(REALVP(vp), va, cr)) != 0)
                return error;
        va->va_fsid = vp->v_vfsp->vfs_fsid;
        return 0;
}

static int
lofs_setattr(struct vnode *vp, struct vattr *va, struct cred *cr)
{
        if (lofs_rdonly(vp))
                return EROFS;
        return VOP_SETATTR(REALVP(vp), va, cr);
}

static int
lofs_access(struct vnode *vp, int mode, struct cred *cr)
{
        if ((mode & VWRITE) != 0 && lofs_rdonly(vp))
                return EROFS;
        return VOP_ACCESS(REALVP(vp), mode, cr);
}

/*
 * ".." at the root is the root: lookup crosses out of a mount itself,
 * and a chroot(2) to the root stops there. Other names are looked up
 * underneath, through the name cache there.
 */
static int
lofs_lookup(struct vnode *dvp, const char *nm, struct vnode **vpp,
    struct cred *cr)
{
        struct vnode *real = REALVP(dvp), *vp;
        int error;

        if (nm[0] == '\0' || strcmp(nm, ".") == 0 ||
            (strcmp(nm, "..") == 0 && (dvp->v_flag & VROOT) != 0)) {
                VN_HOLD(dvp);
                *vpp = dvp;
                return 0;
        }
        if (is_dots(nm) || (vp = dnlc_lookup(real, nm)) == NULL) {
                if ((error = VOP_LOOKUP(real, nm, &vp, cr)) != 0)
                        return error;
                if (!is_dots(nm))
                        dnlc_enter(real, nm, vp);
        }
        return lofs_node(VFSTOLM(dvp->v_vfsp), vp, vpp);
}

static int
lofs_create(struct vnode *dvp, const char *nm, struct vattr *va, int excl,
    struct vnode **vpp, struct cred *cr)
{
        struct vnode *vp;
        int error;

        if (lofs_rdonly(dvp))
                return EROFS;
        if ((error = VOP_CREATE(REALVP(dvp), nm, va, excl, &vp, cr)) != 0)
                return error;
        return lofs_node(VFSTOLM(dvp->v_vfsp), vp, vpp);
}

static int
lofs_remove(struct vnode *dvp, const char *nm, struct cred *cr)
{
        int error;

        if (lofs_rdonly(dvp))
                return EROFS;
        if ((error = VOP_REMOVE(REALVP(dvp), nm, cr)) == 0)
                dnlc_remove(REALVP(dvp), nm);
        return error;
}

/* vp is in this mount (vn_linkat checks), so underneath it is too. */
static int
lofs_link(struct vnode *tdvp, struct vnode *vp, const char *nm,
    struct cred *cr)
{
        if (lofs_rdonly(tdvp))
                return EROFS;
        return VOP_LINK(REALVP(tdvp), vn_realvp(vp), nm, cr);
}

static int
lofs_rename(struct vnode *sdvp, const char *snm, struct vnode *tdvp,
    const char *tnm, struct cred *cr)
{
        struct vnode *rs = REALVP(sdvp), *rt = vn_realvp(tdvp);
        int error;

        if (lofs_rdonly(sdvp))
                return EROFS;
        if ((error = VOP_RENAME(rs, snm, rt, tnm, cr)) == 0) {
                dnlc_remove(rs, snm);
                dnlc_remove(rt, tnm);
        }
        return error;
}

static int
lofs_mkdir(struct vnode *dvp, const char *nm, struct vattr *va,
    struct vnode **vpp, struct cred *cr)
{
        struct vnode *vp;
        int error;

        if (lofs_rdonly(dvp))
                return EROFS;
        if ((error = VOP_MKDIR(REALVP(dvp), nm, va, &vp, cr)) != 0)
                return error;
        return lofs_node(VFSTOLM(dvp->v_vfsp), vp, vpp);
}

static int
lofs_rmdir(struct vnode *dvp, const char *nm, struct cred *cr)
{
        int error;

        if (lofs_rdonly(dvp))
                return EROFS;
        if ((error = VOP_RMDIR(REALVP(dvp), nm, cr)) == 0)
                dnlc_remove(REALVP(dvp), nm);
        return error;
}

static int
lofs_readdir(struct vnode *vp, struct uio *uio, int *eofp, struct cred *cr)
{
        return VOP_READDIR(REALVP(vp), uio, eofp, cr);
}

static int
lofs_symlink(struct vnode *dvp, const char *nm, struct vattr *va,
    const char *target, struct cred *cr)
{
        if (lofs_rdonly(dvp))
                return EROFS;
        return VOP_SYMLINK(REALVP(dvp), nm, va, target, cr);
}

static int
lofs_readlink(struct vnode *vp, struct uio *uio, struct cred *cr)
{
        return VOP_READLINK(REALVP(vp), uio, cr);
}

static int
lofs_fsync(struct vnode *vp, struct cred *cr)
{
        return VOP_FSYNC(REALVP(vp), cr);
}

/* Nothing caches an unreferenced lofs vnode: let the node go. */
static int
lofs_inactive(struct vnode *vp, struct cred *cr __unused)
{
        return lofs_node_free(vp, 0) == 0 ? VN_INACTIVE_NOCACHE :
            VN_INACTIVE_CACHE;
}

static int
lofs_reclaim(struct vnode *vp, int flags)
{
        return lofs_node_free(vp, (flags & VRC_NOWAIT) != 0);
}

/*
 * Pages are the file's: mappings use the vnode underneath, and these
 * pass through for anyone else.
 */
static int
lofs_putpage(struct vnode *vp, int flags, struct cred *cr)
{
        return VOP_PUTPAGE(REALVP(vp), flags, cr);
}

static int
lofs_getpage(struct vnode *vp, off_t off, struct page **ppp,
    struct cred *cr)
{
        return VOP_GETPAGE(REALVP(vp), off, ppp, cr);
}

static int
lofs_poll(struct vnode *vp, short events, short *reventsp,
    struct pollhead **phpp, struct cred *cr)
{
        return VOP_POLL(REALVP(vp), events, reventsp, phpp, cr);
}

static int
lofs_ioctl(struct vnode *vp, unsigned long cmd, uint64_t arg, int flag,
    struct cred *cr, int64_t *rvalp)
{
        return VOP_IOCTL(REALVP(vp), cmd, arg, flag, cr, rvalp);
}

const struct vnodeops lofs_vnodeops = {
        lofs_open,
        lofs_close,
        lofs_read,
        lofs_write,
        lofs_getattr,
        lofs_setattr,
        lofs_access,
        lofs_lookup,
        lofs_create,
        lofs_remove,
        lofs_link,
        lofs_rename,
        lofs_mkdir,
        lofs_rmdir,
        lofs_readdir,
        lofs_symlink,
        lofs_readlink,
        lofs_fsync,
        lofs_inactive,
        lofs_putpage,
        lofs_reclaim,
        lofs_getpage,
        lofs_poll,
        lofs_ioctl,
        NULL, NULL
};
