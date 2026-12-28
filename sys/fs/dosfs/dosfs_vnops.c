/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * dosfs vnode operations. See dosfs.h for what FAT can and cannot hold,
 * and for the locking. Name-space operations run under dm_lock and
 * release nodes with dosfs_rele_locked(), as ext2fs does.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/stat.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vfs.h>
#include <sys/vnode.h>

#include <machine/param.h>

#include <vm/page.h>
#include <vm/pvn.h>

#include "fs/dosfs/dosfs.h"

static int
is_dot(const char *nm)
{
        return strcmp(nm, ".") == 0 || strcmp(nm, "..") == 0;
}

static int
is_root(const struct dosnode *dp)
{
        return (DTOV(dp)->v_flag & VROOT) != 0;
}

/* The mode FAT's attributes stand for. */
static mode_t
dos_mode(const struct dosnode *dp)
{
        if (DTOV(dp)->v_type == VDIR)
                return 0755;
        return (dp->d_attr & DOS_ATTR_RDONLY) != 0 ? 0444 : 0644;
}

/* The node's modification time set to now (and its access date). */
static void
touch(struct dosnode *dp)
{
        dosfs_settime(dosfs_now(), &dp->d_mdate, &dp->d_mtime);
        dp->d_adate = dp->d_mdate;
        dp->d_attr |= DOS_ATTR_ARCHIVE;
}

/* A new entry for a file or directory, its times now. */
static void
new_entry(struct dos_dirent *de, uint8_t attr)
{
        memset(de, 0, sizeof(*de));
        de->de_attr = attr;
        dosfs_settime(dosfs_now(), &de->de_cdate, &de->de_ctime);
        de->de_mdate = de->de_adate = de->de_cdate;
        de->de_mtime = de->de_ctime;
}

/* Look nm up in dp, returning the node held. dm_lock is held. */
static int
lookup_locked(struct dosnode *dp, const char *nm, struct dos_found *f,
    struct dosnode **npp)
{
        int error;

        if (strcmp(nm, ".") == 0 || nm[0] == '\0' ||
            (is_root(dp) && strcmp(nm, "..") == 0)) {
                VN_HOLD(DTOV(dp));
                *npp = dp;
                f->fd_off = f->fd_first = 0;
                return 0;
        }
        if (dp->d_deleted)
                return ENOENT;
        if ((error = dosfs_dirlook(dp, nm, f)) != 0)
                return error;
        return dosfs_vget(dp->d_mnt, dp, f, npp);
}

static int
dosfs_open(struct vnode **vpp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
dosfs_close(struct vnode *vp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
dosfs_access(struct vnode *vp, int mode, struct cred *cr)
{
        struct dosnode *dp = VTOD(vp);

        if ((mode & VWRITE) != 0 && dp->d_mnt->dm_ronly)
                return EROFS;
        return vaccess(vp->v_type, dos_mode(dp), 0, 0, mode, cr);
}

static int
dosfs_getattr(struct vnode *vp, struct vattr *va, struct cred *cr __unused)
{
        struct dosnode *dp = VTOD(vp);
        struct dosmount *dm = dp->d_mnt;
        uint64_t mtime;

        mutex_lock(&dm->dm_lock);
        mtime = dosfs_gettime(dp->d_mdate, dp->d_mtime);
        va->va_type = vp->v_type;
        va->va_mode = dos_mode(dp);
        va->va_uid = 0;
        va->va_gid = 0;
        va->va_fsid = vp->v_vfsp->vfs_fsid;
        va->va_nodeid = dp->d_id;
        va->va_nlink = vp->v_type == VDIR ? 2 : 1;
        va->va_size = (off_t)dp->d_size;
        va->va_mtime.tv_sec = (time_t)mtime;
        va->va_ctime.tv_sec = (time_t)mtime;
        va->va_atime.tv_sec = (time_t)dosfs_gettime(dp->d_adate, 0);
        if (va->va_atime.tv_sec == 0)
                va->va_atime.tv_sec = (time_t)mtime;
        va->va_atime.tv_nsec = va->va_mtime.tv_nsec = va->va_ctime.tv_nsec = 0;
        va->va_rdev = 0;
        va->va_blksize = dm->dm_csize;
        va->va_nblocks = (dp->d_size + dm->dm_csize - 1) / dm->dm_csize *
            (dm->dm_csize / 512);
        mutex_unlock(&dm->dm_lock);
        return 0;
}

static int
dosfs_setattr(struct vnode *vp, struct vattr *va, struct cred *cr __unused)
{
        struct dosnode *dp = VTOD(vp);
        struct dosmount *dm = dp->d_mnt;
        int error = 0;

        if (dm->dm_ronly)
                return EROFS;
        /* There is one owner, and no other mode bits to keep. */
        if (((va->va_mask & AT_UID) != 0 && va->va_uid != 0) ||
            ((va->va_mask & AT_GID) != 0 && va->va_gid != 0))
                return EPERM;
        if ((va->va_mask & AT_SIZE) != 0) {
                if (vp->v_type == VDIR)
                        return EISDIR;
                if (vp->v_type != VREG || va->va_size < 0)
                        return EINVAL;
                if ((uint64_t)va->va_size > DOS_MAXFILESIZE)
                        return EFBIG;
                if (vp->v_nmap != 0)
                        return ETXTBSY;
                mrupdate(&dp->d_rwlock);
        }
        mutex_lock(&dm->dm_lock);
        if ((va->va_mask & AT_SIZE) != 0) {
                if ((error = dosfs_truncate(dp, (uint64_t)va->va_size)) == 0)
                        touch(dp);
        }
        if ((va->va_mask & AT_MODE) != 0 && vp->v_type == VREG) {
                if ((va->va_mode & 0222) == 0)
                        dp->d_attr |= DOS_ATTR_RDONLY;
                else
                        dp->d_attr &= (uint8_t)~DOS_ATTR_RDONLY;
        }
        if ((va->va_mask & AT_MTIME) != 0)
                dosfs_settime((uint64_t)(va->va_mtime.tv_sec < 0 ? 0 :
                    va->va_mtime.tv_sec), &dp->d_mdate, &dp->d_mtime);
        if ((va->va_mask & AT_ATIME) != 0) {
                uint16_t t;

                dosfs_settime((uint64_t)(va->va_atime.tv_sec < 0 ? 0 :
                    va->va_atime.tv_sec), &dp->d_adate, &t);
        }
        if (error == 0)
                error = dosfs_update(dp);
        mutex_unlock(&dm->dm_lock);
        if ((va->va_mask & AT_SIZE) != 0)
                mrunlock(&dp->d_rwlock);
        return error;
}

static int
dosfs_lookup(struct vnode *dvp, const char *nm, struct vnode **vpp,
    struct cred *cr __unused)
{
        struct dosnode *dp = VTOD(dvp), *np;
        struct dosmount *dm = dp->d_mnt;
        struct dos_found *f;
        int error;

        if (dvp->v_type != VDIR)
                return ENOTDIR;
        f = kmem_alloc(sizeof(*f), KM_SLEEP);
        mutex_lock(&dm->dm_lock);
        error = lookup_locked(dp, nm, f, &np);
        mutex_unlock(&dm->dm_lock);
        kmem_free(f, sizeof(*f));
        if (error == 0)
                *vpp = DTOV(np);
        return error;
}

static int
dosfs_create(struct vnode *dvp, const char *nm, struct vattr *va, int excl,
    struct vnode **vpp, struct cred *cr __unused)
{
        struct dosnode *dp = VTOD(dvp), *np;
        struct dosmount *dm = dp->d_mnt;
        struct dos_found *f;
        int error;

        if (dm->dm_ronly)
                return EROFS;
        if (va->va_type != VREG)
                return EPERM;           /* no special files on FAT */
        if (is_dot(nm))
                return EEXIST;
        f = kmem_alloc(sizeof(*f), KM_SLEEP);
        mutex_lock(&dm->dm_lock);
        if ((error = lookup_locked(dp, nm, f, &np)) == 0) {
                if (excl == EXCL)
                        error = EEXIST;
                else if (DTOV(np)->v_type == VDIR)
                        error = EISDIR;
                if (error != 0)
                        dosfs_rele_locked(np);
                else
                        *vpp = DTOV(np);
                goto out;
        }
        if (error != ENOENT || dp->d_deleted) {
                error = error == ENOENT ? ENOENT : error;
                goto out;
        }
        if ((error = dosfs_namecheck(nm)) != 0)
                goto out;
        new_entry(&f->fd_de, DOS_ATTR_ARCHIVE |
            ((va->va_mode & 0222) == 0 ? DOS_ATTR_RDONLY : 0));
        if ((error = dosfs_direnter(dp, nm, &f->fd_de, &f->fd_off)) != 0)
                goto out;
        f->fd_first = f->fd_off;
        if ((error = dosfs_vget(dm, dp, f, &np)) == 0)
                *vpp = DTOV(np);
out:
        mutex_unlock(&dm->dm_lock);
        kmem_free(f, sizeof(*f));
        return error;
}

static int
dosfs_remove(struct vnode *dvp, const char *nm, struct cred *cr __unused)
{
        struct dosnode *dp = VTOD(dvp), *np;
        struct dosmount *dm = dp->d_mnt;
        struct dos_found *f;
        int error;

        if (dm->dm_ronly)
                return EROFS;
        if (is_dot(nm))
                return EINVAL;
        f = kmem_alloc(sizeof(*f), KM_SLEEP);
        mutex_lock(&dm->dm_lock);
        if ((error = lookup_locked(dp, nm, f, &np)) == 0) {
                if (DTOV(np)->v_type == VDIR)
                        error = EPERM;
                else if ((error = dosfs_dirremove(dp, f)) == 0)
                        dosfs_delete(np);
                dosfs_rele_locked(np);
        }
        mutex_unlock(&dm->dm_lock);
        kmem_free(f, sizeof(*f));
        return error;
}

/* FAT has no links, hard or symbolic. */
static int
dosfs_link(struct vnode *tdvp __unused, struct vnode *svp __unused,
    const char *nm __unused, struct cred *cr __unused)
{
        return EPERM;
}

static int
dosfs_symlink(struct vnode *dvp __unused, const char *nm __unused,
    struct vattr *va __unused, const char *target __unused,
    struct cred *cr __unused)
{
        return EPERM;
}

static int
dosfs_readlink(struct vnode *vp __unused, struct uio *uio __unused,
    struct cred *cr __unused)
{
        return EINVAL;
}

static int
dosfs_rename(struct vnode *sdvp, const char *snm, struct vnode *tdvp,
    const char *tnm, struct cred *cr __unused)
{
        struct dosnode *sdp = VTOD(sdvp), *tdp = VTOD(tdvp);
        struct dosmount *dm = sdp->d_mnt;
        struct dosnode *sip = NULL, *tip = NULL;
        struct dos_found *sf, *tf;
        struct dos_dirent de;
        uint32_t off;
        int isdir, recase = 0, error;

        if (dm->dm_ronly)
                return EROFS;
        if (is_dot(snm) || is_dot(tnm))
                return EINVAL;
        sf = kmem_alloc(sizeof(*sf), KM_SLEEP);
        tf = kmem_alloc(sizeof(*tf), KM_SLEEP);
        mutex_lock(&dm->dm_lock);
        if ((error = lookup_locked(sdp, snm, sf, &sip)) != 0)
                goto out;
        isdir = DTOV(sip)->v_type == VDIR;
        if (tdp->d_deleted) {
                error = ENOENT;
                goto out;
        }
        if ((error = dosfs_namecheck(tnm)) != 0)
                goto out;
        error = lookup_locked(tdp, tnm, tf, &tip);
        if (error == ENOENT) {
                tip = NULL;
        } else if (error != 0) {
                goto out;
        } else if (tip == sip) {
                /* The same file: only a change of case is a rename. */
                dosfs_rele_locked(tip);
                tip = NULL;
                if (sdp != tdp || strcmp(snm, tnm) == 0)
                        goto out;
                recase = 1;
        } else if (isdir && DTOV(tip)->v_type != VDIR) {
                error = ENOTDIR;
                goto out;
        } else if (!isdir && DTOV(tip)->v_type == VDIR) {
                error = EISDIR;
                goto out;
        } else if (DTOV(tip)->v_vfsmountedhere != NULL) {
                error = EBUSY;
                goto out;
        } else if (isdir) {
                int empty = dosfs_dirempty(tip);

                if (empty <= 0) {
                        error = empty < 0 ? -empty : ENOTEMPTY;
                        goto out;
                }
        }
        error = 0;

        /* A directory may not move into its own subtree. */
        if (isdir && sdp != tdp && !is_root(tdp)) {
                uint32_t cur = tdp->d_start;

                while (cur != 0) {
                        if (cur == sip->d_start) {
                                error = EINVAL;
                                goto out;
                        }
                        if ((error = dosfs_dotdot(dm, cur, &cur)) != 0)
                                goto out;
                }
        }

        if (tip != NULL) {
                if ((error = dosfs_dirremove(tdp, tf)) != 0)
                        goto out;
                dosfs_delete(tip);
        }
        /*
         * The new entry first, then the old one freed: a failure leaves
         * the file where it was. Its contents are the node's.
         */
        de = sf->fd_de;
        de.de_attr = sip->d_attr;
        dosfs_setcluster(&de, sip->d_start);
        de.de_size = isdir ? 0 : (uint32_t)sip->d_size;
        de.de_mtime = sip->d_mtime;
        de.de_mdate = sip->d_mdate;
        de.de_adate = sip->d_adate;
        if (recase) {
                /* Its old entries go first, or the short name would clash. */
                if ((error = dosfs_dirremove(sdp, sf)) != 0 ||
                    (error = dosfs_direnter(tdp, tnm, &de, &off)) != 0)
                        goto out;
        } else {
                if ((error = dosfs_direnter(tdp, tnm, &de, &off)) != 0 ||
                    (error = dosfs_dirremove(sdp, sf)) != 0)
                        goto out;
        }
        if (isdir && sdp != tdp &&
            (error = dosfs_setdotdot(dm, sip->d_start,
            is_root(tdp) ? 0 : tdp->d_start)) != 0)
                goto out;
        sip->d_ntres = de.de_ntres;
        dosfs_rehash(sip, tdp->d_start, off);
        error = dosfs_update(sip);
out:
        if (tip != NULL)
                dosfs_rele_locked(tip);
        if (sip != NULL)
                dosfs_rele_locked(sip);
        mutex_unlock(&dm->dm_lock);
        kmem_free(sf, sizeof(*sf));
        kmem_free(tf, sizeof(*tf));
        return error;
}

static int
dosfs_mkdir(struct vnode *dvp, const char *nm, struct vattr *va __unused,
    struct vnode **vpp, struct cred *cr __unused)
{
        struct dosnode *dp = VTOD(dvp), *np;
        struct dosmount *dm = dp->d_mnt;
        struct dos_found *f;
        uint32_t cl;
        int error;

        if (dm->dm_ronly)
                return EROFS;
        if (is_dot(nm))
                return EEXIST;
        f = kmem_alloc(sizeof(*f), KM_SLEEP);
        mutex_lock(&dm->dm_lock);
        if ((error = lookup_locked(dp, nm, f, &np)) == 0) {
                dosfs_rele_locked(np);
                error = EEXIST;
                goto out;
        }
        if (error != ENOENT)
                goto out;
        if (dp->d_deleted) {
                error = ENOENT;
                goto out;
        }
        if ((error = dosfs_namecheck(nm)) != 0)
                goto out;
        if ((error = dosfs_clalloc(dm, 0, &cl)) != 0)
                goto out;
        dosfs_clzero(dm, cl);
        if ((error = dosfs_vget_dir(dm, cl, &np)) != 0) {
                (void)dosfs_clfree(dm, cl);
                goto out;
        }
        new_entry(&f->fd_de, DOS_ATTR_DIR);
        np->d_mtime = f->fd_de.de_mtime;
        np->d_mdate = f->fd_de.de_mdate;
        dosfs_setcluster(&f->fd_de, cl);
        if ((error = dosfs_dirinit(np, cl, is_root(dp) ? 0 : dp->d_start)) !=
            0 || (error = dosfs_direnter(dp, nm, &f->fd_de, &f->fd_off)) !=
            0) {
                dosfs_delete(np);       /* its cluster freed with it */
                dosfs_rele_locked(np);
                goto out;
        }
        np->d_dirclust = dp->d_start;
        np->d_diroff = f->fd_off;
        np->d_hasent = 1;
        np->d_attr = f->fd_de.de_attr;
        np->d_ntres = f->fd_de.de_ntres;
        np->d_ctime = f->fd_de.de_ctime;
        np->d_cdate = f->fd_de.de_cdate;
        np->d_adate = f->fd_de.de_adate;
        *vpp = DTOV(np);
out:
        mutex_unlock(&dm->dm_lock);
        kmem_free(f, sizeof(*f));
        return error;
}

static int
dosfs_rmdir(struct vnode *dvp, const char *nm, struct cred *cr __unused)
{
        struct dosnode *dp = VTOD(dvp), *np;
        struct dosmount *dm = dp->d_mnt;
        struct dos_found *f;
        int error, empty;

        if (dm->dm_ronly)
                return EROFS;
        if (is_dot(nm))
                return EINVAL;
        f = kmem_alloc(sizeof(*f), KM_SLEEP);
        mutex_lock(&dm->dm_lock);
        if ((error = lookup_locked(dp, nm, f, &np)) != 0)
                goto out;
        if (DTOV(np)->v_type != VDIR)
                error = ENOTDIR;
        else if (DTOV(np)->v_vfsmountedhere != NULL)
                error = EBUSY;
        else if ((empty = dosfs_dirempty(np)) <= 0)
                error = empty < 0 ? -empty : ENOTEMPTY;
        else if ((error = dosfs_dirremove(dp, f)) == 0)
                dosfs_delete(np);
        dosfs_rele_locked(np);
out:
        mutex_unlock(&dm->dm_lock);
        kmem_free(f, sizeof(*f));
        return error;
}

static int
dosfs_readdir(struct vnode *vp, struct uio *uio, int *eofp,
    struct cred *cr __unused)
{
        struct dosnode *dp = VTOD(vp);
        struct dosmount *dm = dp->d_mnt;
        int error;

        if (vp->v_type != VDIR)
                return ENOTDIR;
        mutex_lock(&dm->dm_lock);
        if (dp->d_deleted) {
                *eofp = 1;
                error = 0;
        } else {
                error = dosfs_readdir_uio(dp, uio, eofp);
        }
        mutex_unlock(&dm->dm_lock);
        return error;
}

static int
dosfs_read(struct vnode *vp, struct uio *uio, int ioflag __unused,
    struct cred *cr __unused)
{
        struct dosnode *dp = VTOD(vp);
        int error = 0;

        if (vp->v_type == VDIR)
                return EISDIR;
        if (uio->uio_offset < 0)
                return EINVAL;
        mraccess(&dp->d_rwlock);
        while (uio->uio_resid > 0 && (uint64_t)uio->uio_offset < dp->d_size) {
                uint64_t idx = (uint64_t)uio->uio_offset / PAGESIZE;
                size_t off = (size_t)((uint64_t)uio->uio_offset % PAGESIZE);
                size_t n = PAGESIZE - off;
                struct page *pp;

                if ((uint64_t)n > dp->d_size - (uint64_t)uio->uio_offset)
                        n = (size_t)(dp->d_size - (uint64_t)uio->uio_offset);
                if ((ssize_t)n > uio->uio_resid)
                        n = (size_t)uio->uio_resid;
                if ((error = dosfs_getpage(dp, idx, 0, &pp)) != 0)
                        break;
                error = uiomove((char *)page_to_kva(pp) + off, n, UIO_READ,
                    uio);
                page_rele(pp);
                if (error != 0)
                        break;
        }
        mrunlock(&dp->d_rwlock);
        return error;
}

/*
 * Write through the page cache, a page at a time. A write starting past
 * the end first grows the file with zeroes to where it starts. Each
 * page's clusters are given to the file before the data goes in.
 * Running out of space or past 4 GB part way is a short write.
 */
static int
dosfs_write(struct vnode *vp, struct uio *uio, int ioflag,
    struct cred *cr __unused)
{
        struct dosnode *dp = VTOD(vp);
        struct dosmount *dm = dp->d_mnt;
        ssize_t start = uio->uio_resid;
        int error = 0;

        if (vp->v_type != VREG)
                return EINVAL;
        if (dm->dm_ronly)
                return EROFS;
        if (uio->uio_offset < 0)
                return EINVAL;
        mrupdate(&dp->d_rwlock);
        mutex_lock(&dm->dm_lock);
        if ((ioflag & IO_APPEND) != 0)
                uio->uio_offset = (off_t)dp->d_size;
        if (uio->uio_resid > 0 && (uint64_t)uio->uio_offset > dp->d_size) {
                if ((uint64_t)uio->uio_offset >= DOS_MAXFILESIZE ||
                    uio->uio_offset >= uio->uio_limit)
                        error = EFBIG;
                else
                        error = dosfs_truncate(dp, (uint64_t)uio->uio_offset);
        }
        while (error == 0 && uio->uio_resid > 0) {
                uint64_t off = (uint64_t)uio->uio_offset;
                size_t n = PAGESIZE - (size_t)(off % PAGESIZE);
                struct page *pp;

                if ((ssize_t)n > uio->uio_resid)
                        n = (size_t)uio->uio_resid;
                if ((off_t)off >= uio->uio_limit || off >= DOS_MAXFILESIZE) {
                        error = EFBIG;
                        break;
                }
                if (n > (uint64_t)uio->uio_limit - off)
                        n = (size_t)((uint64_t)uio->uio_limit - off);
                if (n > DOS_MAXFILESIZE - off)
                        n = (size_t)(DOS_MAXFILESIZE - off);
                if ((error = dosfs_getpage(dp, off / PAGESIZE,
                    n == PAGESIZE, &pp)) != 0)
                        break;
                if ((error = dosfs_extend(dp, (uint32_t)((off + n - 1) /
                    dm->dm_csize), (int64_t)(off / PAGESIZE))) != 0) {
                        page_rele(pp);
                        break;
                }
                error = uiomove((char *)page_to_kva(pp) + off % PAGESIZE, n,
                    UIO_WRITE, uio);
                page_setdirty(pp);
                page_rele(pp);
                if ((uint64_t)uio->uio_offset > dp->d_size)
                        dp->d_size = (uint64_t)uio->uio_offset;
                if (error != 0)
                        break;
        }
        if (uio->uio_resid != start) {
                touch(dp);
                if (error == ENOSPC || error == EFBIG)
                        error = 0;
        }
        if (dosfs_update(dp) != 0 && error == 0)
                error = EIO;
        mutex_unlock(&dm->dm_lock);
        if ((ioflag & IO_SYNC) != 0 && error == 0)
                error = dosfs_flushpages(dp);
        mrunlock(&dp->d_rwlock);
        return error;
}

static int
dosfs_fsync(struct vnode *vp, struct cred *cr)
{
        int error = VOP_PUTPAGE(vp, 0, cr);
        int e = VFS_SYNC(vp->v_vfsp, cr);

        return error != 0 ? error : e;
}

static int
dosfs_inactive(struct vnode *vp, struct cred *cr __unused)
{
        struct dosmount *dm = VTOD(vp)->d_mnt;
        int r;

        mutex_lock(&dm->dm_lock);
        r = dosfs_inactive_vp(vp);
        mutex_unlock(&dm->dm_lock);
        return r;
}

/* A page of the file for a mapping, held; past the end is an error. */
static int
dosfs_vop_getpage(struct vnode *vp, off_t off, struct page **ppp,
    struct cred *cr __unused)
{
        struct dosnode *dp = VTOD(vp);
        int error;

        if (vp->v_type != VREG)
                return ENODEV;
        mraccess(&dp->d_rwlock);
        if (off < 0 || (uint64_t)off >= dp->d_size)
                error = EFAULT;
        else
                error = dosfs_getpage(dp, (uint64_t)off / PAGESIZE, 0, ppp);
        mrunlock(&dp->d_rwlock);
        return error;
}

static int
dosfs_putpage(struct vnode *vp, int flags __unused, struct cred *cr __unused)
{
        struct dosnode *dp = VTOD(vp);
        int error;

        if (vp->v_type != VREG)
                return 0;
        mraccess(&dp->d_rwlock);
        error = dosfs_flushpages(dp);
        mrunlock(&dp->d_rwlock);
        return error;
}

const struct vnodeops dosfs_vnodeops = {
        dosfs_open,
        dosfs_close,
        dosfs_read,
        dosfs_write,
        dosfs_getattr,
        dosfs_setattr,
        dosfs_access,
        dosfs_lookup,
        dosfs_create,
        dosfs_remove,
        dosfs_link,
        dosfs_rename,
        dosfs_mkdir,
        dosfs_rmdir,
        dosfs_readdir,
        dosfs_symlink,
        dosfs_readlink,
        dosfs_fsync,
        dosfs_inactive,
        dosfs_putpage,
        dosfs_reclaim,
        dosfs_vop_getpage,
        fs_poll, NULL, NULL, NULL
};
