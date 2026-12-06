/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

#include <sys/blkdev.h>
#include <sys/buf.h>
#include <sys/errno.h>
#include <sys/file.h>
#include <sys/kmem.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vfs.h>

#include <machine/param.h>
#include <vm/page.h>
#include <vm/pvn.h>

#include "fs/xfs/xfs.h"

static const struct vnodeops xfs_vnodeops;

static unsigned
inode_hash(uint64_t ino)
{
        return (unsigned)(ino ^ (ino >> 32)) % XFS_HASH_SIZE;
}

int
xfs_vget(struct xfs_mount *xm, uint64_t ino, struct vnode **vpp)
{
        unsigned key = inode_hash(ino);
        struct xfs_inode *ip;
        int error;

        mutex_lock(&xm->lock);
        for (ip = xm->inodes[key]; ip != NULL; ip = ip->next) {
                if (ip->attr.va_nodeid == ino) {
                        VN_HOLD(ip->vp);
                        *vpp = ip->vp;
                        mutex_unlock(&xm->lock);
                        return 0;
                }
        }
        error = xfs_read_inode(xm, ino, &ip);
        if (error == 0) {
                ip->attr.va_fsid = xm->vfs->vfs_fsid;
                ip->vp = vn_alloc(xm->vfs, ip->attr.va_type, &xfs_vnodeops, ip);
                if (ino == xm->root)
                        ip->vp->v_flag |= VROOT;
                ip->next = xm->inodes[key];
                xm->inodes[key] = ip;
                *vpp = ip->vp;
        }
        mutex_unlock(&xm->lock);
        return error;
}

static int
xfs_reclaim(struct vnode *vp, int flags)
{
        struct xfs_inode *ip = vp->v_data;
        struct xfs_mount *xm = ip->mount;
        struct xfs_inode **link;
        int held = mutex_owned(&xm->lock);
        int error = EBUSY;

        if (!held) {
                if (flags & VRC_NOWAIT) {
                        if (!mutex_trylock(&xm->lock))
                                return EBUSY;
                } else {
                        mutex_lock(&xm->lock);
                }
        }
        if (vp->v_count == 0) {
                for (link = &xm->inodes[inode_hash(ip->attr.va_nodeid)];
                    *link != ip; link = &(*link)->next)
                        ;
                *link = ip->next;
                vp->v_data = NULL;
                xfs_free_inode(ip);
                error = 0;
        }
        if (!held)
                mutex_unlock(&xm->lock);
        return error;
}

static int
xfs_mountfs(struct vfs *vfsp, const void *data, struct cred *cr __unused)
{
        const struct xfs_args *args = data;
        struct xfs_mount *xm;
        struct xfs_inode *probe;
        char special[VFS_SPECSZ];
        int error;

        if (args == NULL || args->dev == NULL)
                return EINVAL;
        snprintf(special, sizeof(special), "/dev/%s", args->dev->bd_name);
        if ((error = vfs_claim_device(vfsp, args->dev)) != 0)
                return error;
        xm = kmem_zalloc(sizeof(*xm), KM_SLEEP);
        xm->dev = args->dev;
        xm->vfs = vfsp;
        error = xfs_super(xm);
        if (error != 0)
                goto fail;
        if (!args->rdonly) {
                printf("xfs: %s: XFS V4 requires a read-only mount\n",
                    xm->dev->bd_name);
                error = EROFS;
                goto fail;
        }
        error = xfs_clean_log(xm);
        if (error != 0 && args->recover) {
                /*
                 * Recovery claims the device exclusively and writes to it.
                 * The mount's claim is dropped for that and taken again
                 * before anything is read for the mount.
                 */
                printf("xfs: %s: replaying the XFS V4 journal\n", xm->dev->bd_name);
                blkdev_unclaim(xm->dev, BLKDEV_IN_USE);
                binval(xm->dev);
                error = xfs_recover(xm);
                binval(xm->dev);
                int claim = blkdev_claim(xm->dev, BLKDEV_IN_USE);

                if (claim != 0) {
                        vfsp->vfs_blkdev = NULL;
                        error = claim;
                        goto fail;
                }
                if (error != 0) {
                        printf("xfs: %s: journal recovery failed (error %d)\n",
                            xm->dev->bd_name, error);
                        goto fail;
                }
                printf("xfs: %s: journal replayed\n", xm->dev->bd_name);
                error = xfs_clean_log(xm);
        }
        if (error != 0) {
                printf("xfs: %s: could not verify a clean XFS V4 journal%s\n",
                    xm->dev->bd_name, args->recover ? "" :
                    "; mount -o recover replays a dirty one");
                goto fail;
        }
        error = xfs_read_inode(xm, xm->root, &probe);
        if (error != 0)
                goto fail;
        error = probe->attr.va_type == VDIR ? 0 : EIO;
        xfs_free_inode(probe);
        if (error != 0)
                goto fail;

        mutex_init(&xm->lock, "xfs inodes");
        vfsp->vfs_bsize = XFS_BLOCK_SIZE;
        vfsp->vfs_data = xm;
        vfsp->vfs_flag |= VFS_RDONLY;
        memcpy(vfsp->vfs_special, special, strlen(special) + 1);
        return 0;

fail:
        binval(xm->dev);
        kmem_free(xm, sizeof(*xm));
        return error;
}

static int
xfs_unmount(struct vfs *vfsp, struct cred *cr __unused)
{
        struct xfs_mount *xm = vfsp->vfs_data;

        /* The generic layer has purged the name cache and free vnodes. */
        mutex_lock(&xm->lock);
        for (unsigned i = 0; i < XFS_HASH_SIZE; i++) {
                if (xm->inodes[i] != NULL) {
                        mutex_unlock(&xm->lock);
                        return EBUSY;
                }
        }
        mutex_unlock(&xm->lock);
        vfsp->vfs_data = NULL;
        binval(xm->dev);
        kmem_free(xm, sizeof(*xm));
        return 0;
}

static int
xfs_root(struct vfs *vfsp, struct vnode **vpp)
{
        struct xfs_mount *xm = vfsp->vfs_data;

        return xfs_vget(xm, xm->root, vpp);
}

static int
xfs_statvfs(struct vfs *vfsp, struct statvfs *sp)
{
        const struct xfs_mount *xm = vfsp->vfs_data;

        memset(sp, 0, sizeof(*sp));
        sp->f_bsize = sp->f_frsize = XFS_BLOCK_SIZE;
        sp->f_blocks = xm->blocks - xm->log_blocks;
        sp->f_bfree = sp->f_bavail = xm->fdblocks;
        sp->f_files = xm->icount;
        sp->f_ffree = sp->f_favail = xm->ifree;
        sp->f_fsid = vfsp->vfs_fsid;
        sp->f_flag = ST_RDONLY;
        sp->f_namemax = 255;
        memcpy(sp->f_basetype, "xfs", 4);
        return 0;
}

static int
xfs_sync(struct vfs *vfsp __unused, struct cred *cr __unused)
{
        return 0;
}

const struct vfsops xfs_vfsops = {
        xfs_mountfs, xfs_unmount, xfs_root, xfs_statvfs, xfs_sync
};

static int
xfs_open(struct vnode **vpp, int flags, struct cred *cr __unused)
{
        /*
         * Device nodes name a device without reaching it: Belka opens
         * devices through devfs, and fifofs stands in for FIFOs.
         */
        if ((*vpp)->v_type == VCHR || (*vpp)->v_type == VBLK)
                return ENXIO;
        return flags & FWRITE ? EROFS : 0;
}

static int
xfs_close(struct vnode *vp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
xfs_access(struct vnode *vp, int mode, struct cred *cr)
{
        const struct xfs_inode *ip = vp->v_data;

        /* Writing a FIFO or device changes no file system state. */
        if ((mode & VWRITE) != 0 && (vp->v_type == VREG ||
            vp->v_type == VDIR || vp->v_type == VLNK))
                return EROFS;
        return vaccess(vp->v_type, ip->attr.va_mode, ip->attr.va_uid,
            ip->attr.va_gid, mode, cr);
}

static int
xfs_getattr(struct vnode *vp, struct vattr *va, struct cred *cr __unused)
{
        const struct xfs_inode *ip = vp->v_data;

        *va = ip->attr;
        return 0;
}

static int
xfs_getpage(struct vnode *vp, off_t off, struct page **ppp,
    struct cred *cr __unused)
{
        struct xfs_inode *ip = vp->v_data;
        struct xfs_extent ex;
        struct page *pp;
        uint64_t index, lbn, subs;
        unsigned char *buf;
        int isnew, error;

        if (vp->v_type != VREG)
                return ENODEV;
        if (off < 0 || off >= ip->attr.va_size)
                return EFAULT;
        CTASSERT(PAGESIZE == XFS_BLOCK_SIZE);
        index = (uint64_t)off / PAGESIZE;
        pp = page_lookup_create(vp, index, &isnew);
        if (pp == NULL)
                return ENOMEM;
        if (isnew) {
                buf = page_to_kva(pp);
                lbn = index;
                error = xfs_find_extent(ip, lbn, &ex);
                if (error == 0 && ex.count != 0 && ex.start <= lbn &&
                    !ex.unwritten) {
                        error = xfs_read_block(ip->mount,
                            ex.disk + lbn - ex.start, buf);
                        subs = (uint64_t)ip->attr.va_size - index * PAGESIZE;
                        if (error == 0 && subs < PAGESIZE)
                                memset(buf + subs, 0, PAGESIZE - subs);
                } else if (error == 0) {
                        memset(buf, 0, PAGESIZE);
                }
                if (error != 0) {
                        page_abort(pp);
                        return error;
                }
                page_unbusy(pp);
        }
        *ppp = pp;
        return 0;
}

static int
xfs_read(struct vnode *vp, struct uio *uio, int flags __unused, struct cred *cr)
{
        const struct xfs_inode *ip = vp->v_data;

        if (vp->v_type == VDIR)
                return EISDIR;
        if (vp->v_type != VREG || uio->uio_offset < 0)
                return EINVAL;
        while (uio->uio_resid > 0 && uio->uio_offset < ip->attr.va_size) {
                off_t remaining = ip->attr.va_size - uio->uio_offset;
                size_t offset = (uint64_t)uio->uio_offset % PAGESIZE;
                size_t n = PAGESIZE - offset;
                struct page *pp;
                int error = xfs_getpage(vp, uio->uio_offset, &pp, cr);

                if (error != 0)
                        return error;
                if ((uint64_t)n > (uint64_t)remaining)
                        n = (size_t)remaining;
                if (n > (size_t)uio->uio_resid)
                        n = (size_t)uio->uio_resid;
                error = uiomove((unsigned char *)page_to_kva(pp) + offset, n,
                    UIO_READ, uio);
                page_rele(pp);
                if (error != 0)
                        return error;
        }
        return 0;
}

static int
xfs_readlink(struct vnode *vp, struct uio *uio, struct cred *cr __unused)
{
        struct xfs_inode *ip = vp->v_data;
        struct xfs_extent ex;
        unsigned char *buf;
        size_t n;
        int error;

        if (vp->v_type != VLNK)
                return EINVAL;
        if (ip->attr.va_size <= 0 || ip->attr.va_size > XFS_SYMLINK_MAX ||
            uio->uio_offset < 0 || uio->uio_resid < 0)
                return EIO;
        if (uio->uio_offset >= ip->attr.va_size)
                return 0;
        n = (size_t)(ip->attr.va_size - uio->uio_offset);
        if (n > (size_t)uio->uio_resid)
                n = (size_t)uio->uio_resid;
        if (ip->format == XFS_LOCAL) {
                if (!xfs_valid_symlink_target(ip->fork, (size_t)ip->attr.va_size))
                        return EIO;
                return uiomove(ip->fork + uio->uio_offset, n, UIO_READ, uio);
        }
        error = xfs_find_extent(ip, 0, &ex);
        if (error != 0)
                return error;
        if (ex.count == 0 || ex.unwritten || ex.start != 0)
                return EIO;
        buf = kmem_alloc(XFS_BLOCK_SIZE, KM_SLEEP);
        error = xfs_read_block(ip->mount, ex.disk, buf);
        if (error == 0 && !xfs_valid_symlink_target(buf, (size_t)ip->attr.va_size))
                error = EIO;
        if (error == 0)
                error = uiomove(buf + uio->uio_offset, n, UIO_READ, uio);
        kmem_free(buf, XFS_BLOCK_SIZE);
        return error;
}

static int
xfs_inactive(struct vnode *vp __unused, struct cred *cr __unused)
{
        return VN_INACTIVE_CACHE;
}

static int
xfs_fsync(struct vnode *vp __unused, struct cred *cr __unused)
{
        return 0;
}

static int
xfs_putpage(struct vnode *vp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
xfs_write(struct vnode *vp __unused, struct uio *uio __unused,
    int flags __unused, struct cred *cr __unused)
{
        return EROFS;
}

static int
xfs_setattr(struct vnode *vp __unused, struct vattr *va __unused,
    struct cred *cr __unused)
{
        return EROFS;
}

static int
xfs_create(struct vnode *dvp __unused, const char *name __unused,
    struct vattr *va __unused, int excl __unused, struct vnode **vpp __unused,
    struct cred *cr __unused)
{
        return EROFS;
}

static int
xfs_remove(struct vnode *dvp __unused, const char *name __unused,
    struct cred *cr __unused)
{
        return EROFS;
}

static int
xfs_link(struct vnode *dvp __unused, struct vnode *vp __unused,
    const char *name __unused, struct cred *cr __unused)
{
        return EROFS;
}

static int
xfs_rename(struct vnode *sdvp __unused, const char *snm __unused,
    struct vnode *tdvp __unused, const char *tnm __unused, struct cred *cr __unused)
{
        return EROFS;
}

static int
xfs_mkdir(struct vnode *dvp __unused, const char *name __unused,
    struct vattr *va __unused, struct vnode **vpp __unused, struct cred *cr __unused)
{
        return EROFS;
}

static int
xfs_symlink(struct vnode *dvp __unused, const char *name __unused,
    struct vattr *va __unused, const char *target __unused, struct cred *cr __unused)
{
        return EROFS;
}

static const struct vnodeops xfs_vnodeops = {
        .vop_open = xfs_open,
        .vop_close = xfs_close,
        .vop_read = xfs_read,
        .vop_write = xfs_write,
        .vop_getattr = xfs_getattr,
        .vop_setattr = xfs_setattr,
        .vop_access = xfs_access,
        .vop_lookup = xfs_lookup,
        .vop_create = xfs_create,
        .vop_remove = xfs_remove,
        .vop_link = xfs_link,
        .vop_rename = xfs_rename,
        .vop_mkdir = xfs_mkdir,
        .vop_rmdir = xfs_remove,
        .vop_readdir = xfs_readdir,
        .vop_symlink = xfs_symlink,
        .vop_readlink = xfs_readlink,
        .vop_fsync = xfs_fsync,
        .vop_inactive = xfs_inactive,
        .vop_putpage = xfs_putpage,
        .vop_reclaim = xfs_reclaim,
        .vop_getpage = xfs_getpage,
        .vop_poll = fs_poll
};
