/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/* Read-only ISO 9660 VFS and vnode operations. */

#include <sys/blkdev.h>
#include <sys/buf.h>
#include <sys/dirent.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vfs.h>

#include <machine/param.h>

#include <vm/page.h>
#include <vm/pvn.h>

#include "fs/iso9660/iso9660.h"

struct iso_node {
        struct iso_node         *in_next;
        struct vnode            *in_vnode;
        struct iso_record       in_record;
        struct vattr            in_attr;
        struct iso_extent       *in_extents;
        size_t                  in_sections;
        char                    in_link[];
};

static const struct vnodeops iso_vnodeops;

static unsigned int
iso_hash(uint64_t id)
{
        return (unsigned int)((id ^ id >> 32) % ISO_HASH_SIZE);
}

static void
iso_node_free(struct iso_node *np)
{
        kmem_free(np->in_extents, np->in_sections * sizeof(*np->in_extents));
        kmem_free(np, sizeof(*np) + (np->in_attr.va_type == VLNK ?
            (size_t)np->in_attr.va_size + 1 : 0));
}

/*
 * Vnode identity and publication are serialized by im_lock. Consume the
 * optional extent map even if the vnode already exists or lookup fails.
 */
static int
iso_vget(struct iso_mount *im, const struct iso_entry *ent,
    struct iso_extent *extents, struct vnode **vpp)
{
        unsigned int h = iso_hash(ent->ie_id);
        struct iso_node *np;
        size_t linklen, extent_bytes = ent->ie_sections * sizeof(*extents);

        if (ent->ie_record.ir_unsupported) {
                kmem_free(extents, extent_bytes);
                return EOPNOTSUPP;
        }
        mutex_lock(&im->im_lock);
        for (np = im->im_hash[h]; np != NULL; np = np->in_next) {
                int matches;

                if (np->in_attr.va_nodeid != ent->ie_id)
                        continue;
                matches = np->in_vnode->v_type == ent->ie_type;
                /* A damaged PX serial must not alias another file. */
                if (matches && ent->ie_type != VDIR)
                        matches = np->in_attr.va_mode == ent->ie_mode &&
                            np->in_attr.va_uid == ent->ie_uid &&
                            np->in_attr.va_gid == ent->ie_gid &&
                            np->in_sections == ent->ie_sections;
                if (matches && ent->ie_type == VREG)
                        matches = (uint64_t)np->in_attr.va_size == ent->ie_size;
                if (matches && ent->ie_type == VREG &&
                    ent->ie_record.ir_size != 0)
                        matches = np->in_record.ir_offset ==
                            ent->ie_record.ir_offset;
                if (matches && extents != NULL)
                        matches = memcmp(np->in_extents, extents,
                            extent_bytes) == 0;
                if (matches && ent->ie_type == VLNK)
                        matches = strcmp(np->in_link, ent->ie_link) == 0;
                if (matches) {
                        VN_HOLD(np->in_vnode);
                        *vpp = np->in_vnode;
                }
                mutex_unlock(&im->im_lock);
                kmem_free(extents, extent_bytes);
                return matches ? 0 : EIO;
        }
        linklen = ent->ie_type == VLNK ? strlen(ent->ie_link) + 1 : 0;
        np = kmem_zalloc(sizeof(*np) + linklen, KM_SLEEP);
        np->in_record = ent->ie_record;
        np->in_extents = extents;
        np->in_sections = ent->ie_sections;
        if (linklen != 0)
                memcpy(np->in_link, ent->ie_link, linklen);
        np->in_attr = (struct vattr){
                .va_mask = AT_ALL,
                .va_type = ent->ie_type,
                .va_mode = ent->ie_mode,
                .va_uid = ent->ie_uid,
                .va_gid = ent->ie_gid,
                .va_fsid = im->im_vfs->vfs_fsid,
                .va_nodeid = ent->ie_id,
                .va_nlink = ent->ie_nlink,
                .va_size = linklen != 0 ? (off_t)(linklen - 1) :
                    (off_t)ent->ie_size,
                .va_atime = ent->ie_atime,
                .va_mtime = ent->ie_mtime,
                .va_ctime = ent->ie_ctime,
                .va_blksize = im->im_block,
                .va_nblocks = ent->ie_blocks
        };
        np->in_vnode = vn_alloc(im->im_vfs, ent->ie_type, &iso_vnodeops, np);
        np->in_next = im->im_hash[h];
        im->im_hash[h] = np;
        *vpp = np->in_vnode;
        mutex_unlock(&im->im_lock);
        return 0;
}

static int
iso_reclaim(struct vnode *vp, int flags)
{
        struct iso_mount *im = vp->v_vfsp->vfs_data;
        struct iso_node *np = vp->v_data;
        struct iso_node **link;
        int mine = mutex_owned(&im->im_lock);

        if (!mine) {
                if ((flags & VRC_NOWAIT) != 0) {
                        if (!mutex_trylock(&im->im_lock))
                                return EBUSY;
                } else {
                        mutex_lock(&im->im_lock);
                }
        }
        if (vp->v_count != 0) {
                if (!mine)
                        mutex_unlock(&im->im_lock);
                return EBUSY;
        }
        link = &im->im_hash[iso_hash(np->in_attr.va_nodeid)];
        while (*link != np)
                link = &(*link)->in_next;
        *link = np->in_next;
        vp->v_data = NULL;
        iso_node_free(np);
        if (!mine)
                mutex_unlock(&im->im_lock);
        return 0;
}

static int
iso_mount(struct vfs *vfsp, const void *data, struct cred *cr __unused)
{
        struct blkdev *dev = (struct blkdev *)(uintptr_t)data;
        struct iso_entry *root;
        struct iso_mount *im;
        uint32_t sector;
        int error;

        if (dev == NULL)
                return EINVAL;
        sector = dev->bd_secsize;
        if (sector != 512 && sector != 1024 && sector != 2048 &&
            sector != 4096)
                return EOPNOTSUPP;
        if (dev->bd_nsectors > UINT64_MAX / sector)
                return EINVAL;
        if ((error = vfs_claim_device(vfsp, dev)) != 0)
                return error;

        im = kmem_zalloc(sizeof(*im), KM_SLEEP);
        root = kmem_zalloc(sizeof(*root), KM_SLEEP);
        im->im_vfs = vfsp;
        im->im_dev = dev;
        im->im_size = dev->bd_nsectors * sector;
        im->im_io = sector > ISO_SECTOR ? sector : ISO_SECTOR;
        mutex_init(&im->im_lock, "iso9660");

        error = iso_probe(im, root);
        if (error == 0) {
                vfsp->vfs_data = im;
                error = iso_vget(im, root, NULL, &im->im_root);
        }
        kmem_free(root, sizeof(*root));
        if (error != 0) {
                vfsp->vfs_data = NULL;
                binval(dev);
                kmem_free(im, sizeof(*im));
                return error;
        }
        im->im_root->v_flag |= VROOT;
        vfsp->vfs_bsize = im->im_block;
        vfsp->vfs_flag |= VFS_RDONLY;
        snprintf(vfsp->vfs_special, sizeof(vfsp->vfs_special), "/dev/%s",
            dev->bd_name);
        return 0;
}

static int
iso_unmount(struct vfs *vfsp, struct cred *cr __unused)
{
        struct iso_mount *im = vfsp->vfs_data;
        struct vnode *root = im->im_root;

        mutex_lock(&im->im_lock);
        for (unsigned int h = 0; h < ISO_HASH_SIZE; h++) {
                for (struct iso_node *np = im->im_hash[h]; np != NULL;
                    np = np->in_next) {
                        if (np->in_vnode != root || root->v_count != 1) {
                                mutex_unlock(&im->im_lock);
                                return EBUSY;
                        }
                }
        }
        iso_node_free(root->v_data);
        root->v_data = NULL;
        vn_gone(root);
        mutex_unlock(&im->im_lock);
        binval(im->im_dev);
        kmem_free(im, sizeof(*im));
        return 0;
}

static int
iso_root(struct vfs *vfsp, struct vnode **vpp)
{
        struct iso_mount *im = vfsp->vfs_data;

        mutex_lock(&im->im_lock);
        *vpp = im->im_root;
        VN_HOLD(*vpp);
        mutex_unlock(&im->im_lock);
        return 0;
}

static int
iso_statvfs(struct vfs *vfsp, struct statvfs *sp)
{
        const struct iso_mount *im = vfsp->vfs_data;

        memset(sp, 0, sizeof(*sp));
        sp->f_bsize = sp->f_frsize = im->im_block;
        sp->f_blocks = im->im_size / im->im_block;
        sp->f_fsid = vfsp->vfs_fsid;
        sp->f_namemax = ISO_NAMEMAX;
        memcpy(sp->f_basetype, "iso9660", sizeof("iso9660"));
        return 0;
}

static int
iso_sync(struct vfs *vfsp __unused, struct cred *cr __unused)
{
        return 0;
}

const struct vfsops iso9660_vfsops = {
        iso_mount, iso_unmount, iso_root, iso_statvfs, iso_sync
};

static int
iso_open(struct vnode **vpp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
iso_close(struct vnode *vp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
iso_getattr(struct vnode *vp, struct vattr *va, struct cred *cr __unused)
{
        const struct iso_node *np = vp->v_data;

        *va = np->in_attr;
        return 0;
}

static int
iso_access(struct vnode *vp, int mode, struct cred *cr)
{
        const struct iso_node *np = vp->v_data;

        if ((mode & VWRITE) != 0)
                return EROFS;
        return vaccess(vp->v_type, np->in_attr.va_mode, np->in_attr.va_uid,
            np->in_attr.va_gid, mode, cr);
}

static int
iso_lookup(struct vnode *dvp, const char *name, struct vnode **vpp,
    struct cred *cr __unused)
{
        struct iso_mount *im = dvp->v_vfsp->vfs_data;
        const struct iso_node *dp = dvp->v_data;
        struct iso_entry *ent;
        uint64_t off = 0;
        int error;

        if (dvp->v_type != VDIR)
                return ENOTDIR;
        if (name[0] == '\0' || strcmp(name, ".") == 0 ||
            ((dvp->v_flag & VROOT) != 0 && strcmp(name, "..") == 0)) {
                VN_HOLD(dvp);
                *vpp = dvp;
                return 0;
        }

        ent = kmem_alloc(sizeof(*ent), KM_SLEEP);
        while ((error = iso_dirnext(im, &dp->in_record, &off, ent)) == 0) {
                if (strcmp(ent->ie_name, name) == 0) {
                        struct iso_extent *extents;

                        error = iso_load_extents(im, &dp->in_record, ent,
                            &extents);
                        if (error == 0)
                                error = iso_vget(im, ent, extents, vpp);
                        break;
                }
        }
        kmem_free(ent, sizeof(*ent));
        return error;
}

static int
iso_readdir(struct vnode *vp, struct uio *uio, int *eofp,
    struct cred *cr __unused)
{
        const struct iso_mount *im = vp->v_vfsp->vfs_data;
        const struct iso_node *np = vp->v_data;
        struct iso_entry *ent;
        union {
                struct dirent de;
                char buf[DIRENT_RECLEN(ISO_NAMEMAX)];
        } record;
        uint64_t off;
        int error;

        if (vp->v_type != VDIR)
                return ENOTDIR;
        if (uio->uio_offset < 0)
                return EINVAL;

        *eofp = 0;
        off = (uint64_t)uio->uio_offset;
        ent = kmem_alloc(sizeof(*ent), KM_SLEEP);
        while ((error = iso_dirnext(im, &np->in_record, &off, ent)) == 0) {
                size_t namelen = strlen(ent->ie_name);
                size_t len = DIRENT_RECLEN(namelen);

                if ((ssize_t)len > uio->uio_resid)
                        break;
                memset(record.buf, 0, len);
                record.de.d_ino = ent->ie_id;
                record.de.d_off = (off_t)off;
                record.de.d_reclen = (uint16_t)len;
                memcpy(record.de.d_name, ent->ie_name, namelen);
                if ((error = uiomove(record.buf, len, UIO_READ, uio)) != 0)
                        break;
                uio->uio_offset = (off_t)off;
        }
        if (error == ENOENT) {
                *eofp = 1;
                uio->uio_offset = (off_t)np->in_record.ir_size;
                error = 0;
        }
        kmem_free(ent, sizeof(*ent));
        return error;
}

static int
iso_file_read(const struct iso_mount *im, const struct iso_node *np,
    uint64_t off, uint8_t *dst, size_t len)
{
        const struct iso_extent *map = np->in_extents;
        size_t lo = 0, hi = np->in_sections;

        if (map == NULL)
                return iso_read(im, np->in_record.ir_offset + off, dst, len);

        /* Find the last section that starts at or before the file offset. */
        while (hi - lo > 1) {
                size_t mid = lo + (hi - lo) / 2;

                if (map[mid].ix_start <= off)
                        lo = mid;
                else
                        hi = mid;
        }
        while (len != 0) {
                uint64_t end = lo + 1 == np->in_sections ?
                    (uint64_t)np->in_attr.va_size : map[lo + 1].ix_start;
                size_t n = end - off < len ? (size_t)(end - off) : len;
                int error = iso_read(im, map[lo].ix_offset +
                    (off - map[lo].ix_start), dst, n);

                if (error != 0)
                        return error;
                len -= n;
                off += n;
                dst += n;
                lo++;
        }
        return 0;
}

static int
iso_getpage(struct vnode *vp, off_t off, struct page **ppp,
    struct cred *cr __unused)
{
        const struct iso_mount *im = vp->v_vfsp->vfs_data;
        const struct iso_node *np = vp->v_data;
        struct page *pp;
        uint64_t base;
        int error, isnew;

        if (vp->v_type != VREG)
                return ENODEV;
        if (off < 0 || off >= np->in_attr.va_size)
                return EFAULT;
        base = (uint64_t)off & ~(uint64_t)PAGEOFFSET;
        pp = page_lookup_create(vp, base / PAGESIZE, &isnew);
        if (pp == NULL)
                return ENOMEM;
        if (isnew) {
                uint64_t left = (uint64_t)np->in_attr.va_size - base;
                size_t len = left < PAGESIZE ? (size_t)left : PAGESIZE;
                uint8_t *dst = page_to_kva(pp);

                error = iso_file_read(im, np, base, dst, len);
                if (error != 0) {
                        page_abort(pp);
                        return error;
                }
                memset(dst + len, 0, PAGESIZE - len);
                page_unbusy(pp);
        }
        *ppp = pp;
        return 0;
}

static int
iso_read_vop(struct vnode *vp, struct uio *uio, int flags __unused,
    struct cred *cr)
{
        const struct iso_node *np = vp->v_data;

        if (vp->v_type != VREG)
                return vp->v_type == VDIR ? EISDIR : EINVAL;
        if (uio->uio_offset < 0)
                return EINVAL;
        while (uio->uio_resid > 0 && uio->uio_offset < np->in_attr.va_size) {
                struct page *pp;
                size_t start = (size_t)(uio->uio_offset & PAGEOFFSET);
                size_t len = PAGESIZE - start;
                int error;

                if ((off_t)len > np->in_attr.va_size - uio->uio_offset)
                        len = (size_t)(np->in_attr.va_size - uio->uio_offset);
                if ((ssize_t)len > uio->uio_resid)
                        len = (size_t)uio->uio_resid;
                error = iso_getpage(vp, uio->uio_offset, &pp, cr);
                if (error != 0)
                        return error;
                error = uiomove((uint8_t *)page_to_kva(pp) + start, len,
                    UIO_READ, uio);
                page_rele(pp);
                if (error != 0)
                        return error;
        }
        return 0;
}

static int
iso_readlink(struct vnode *vp, struct uio *uio, struct cred *cr __unused)
{
        struct iso_node *np = vp->v_data;

        if (vp->v_type != VLNK)
                return EINVAL;
        return uiomove(np->in_link, (size_t)np->in_attr.va_size, UIO_READ, uio);
}

static int
iso_inactive(struct vnode *vp __unused, struct cred *cr __unused)
{
        return VN_INACTIVE_CACHE;
}

static int
iso_fsync(struct vnode *vp __unused, struct cred *cr __unused)
{
        return 0;
}

static int
iso_putpage(struct vnode *vp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
iso_write(struct vnode *vp __unused, struct uio *ui __unused,
    int flags __unused, struct cred *cr __unused)
{
        return EROFS;
}

static int
iso_setattr(struct vnode *vp __unused, struct vattr *va __unused,
    struct cred *cr __unused)
{
        return EROFS;
}

static int
iso_create(struct vnode *vp __unused, const char *name __unused,
    struct vattr *va __unused, int excl __unused, struct vnode **vpp __unused,
    struct cred *cr __unused)
{
        return EROFS;
}

static int
iso_remove(struct vnode *vp __unused, const char *name __unused,
    struct cred *cr __unused)
{
        return EROFS;
}

static int
iso_link(struct vnode *dvp __unused, struct vnode *vp __unused,
    const char *name __unused, struct cred *cr __unused)
{
        return EROFS;
}

static int
iso_rename(struct vnode *svp __unused, const char *src __unused,
    struct vnode *dvp __unused, const char *dst __unused,
    struct cred *cr __unused)
{
        return EROFS;
}

static int
iso_mkdir(struct vnode *vp __unused, const char *name __unused,
    struct vattr *va __unused, struct vnode **vpp __unused,
    struct cred *cr __unused)
{
        return EROFS;
}

static int
iso_symlink(struct vnode *vp __unused, const char *name __unused,
    struct vattr *va __unused, const char *target __unused,
    struct cred *cr __unused)
{
        return EROFS;
}

static const struct vnodeops iso_vnodeops = {
        .vop_open = iso_open,
        .vop_close = iso_close,
        .vop_read = iso_read_vop,
        .vop_write = iso_write,
        .vop_getattr = iso_getattr,
        .vop_setattr = iso_setattr,
        .vop_access = iso_access,
        .vop_lookup = iso_lookup,
        .vop_create = iso_create,
        .vop_remove = iso_remove,
        .vop_link = iso_link,
        .vop_rename = iso_rename,
        .vop_mkdir = iso_mkdir,
        .vop_rmdir = iso_remove,
        .vop_readdir = iso_readdir,
        .vop_symlink = iso_symlink,
        .vop_readlink = iso_readlink,
        .vop_fsync = iso_fsync,
        .vop_inactive = iso_inactive,
        .vop_putpage = iso_putpage,
        .vop_reclaim = iso_reclaim,
        .vop_getpage = iso_getpage,
        .vop_poll = fs_poll
};
