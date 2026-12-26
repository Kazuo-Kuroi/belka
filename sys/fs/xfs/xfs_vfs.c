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
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/vfs.h>

#include <machine/atomic.h>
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

/*
 * Ordinary writes use the verified V4 geometry. The experimental mount
 * option can use the writer's operations on other readable geometries.
 * Both need a clock that fits their timestamp codec and aligned inode chunks.
 */
static int
writer_allowed(struct xfs_mount *xm, const struct xfs_args *args)
{
        const unsigned ishift = xm->ag_shift + xm->inop_shift;
        struct timespec now;

        if (args->rdonly)
                return EINVAL;
        if (xm->dev->bd_readonly)
                return EROFS;
        gethrestime(&now);
        if (!xfs_time_fits(xm, &now)) {
                printf("xfs: %s: the clock is outside the %s timestamp range\n",
                    xm->dev->bd_name, xm->native ? "Belka native" : "XFS V4");
                return EROFS;
        }
        if (!xm->inode_align) {
                printf("xfs: %s: the writer needs aligned inode chunks\n",
                    xm->dev->bd_name);
                return EOPNOTSUPP;
        }
        if (!args->writer && (xm->sector_size != xm->dev->bd_secsize ||
            xm->dir_shift != 0 || xm->inode_size != 256 ||
            xm->agcount > ((UINT64_C(1) << 32) >> ishift))) {
                printf("xfs: %s: geometry is outside the XFS V4 write profile; "
                    "use -o ro or -o writer\n", xm->dev->bd_name);
                return EOPNOTSUPP;
        }
        return 0;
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
        if ((!args->rdonly || args->writer) && (error = writer_allowed(xm, args)) != 0)
                goto fail;
        error = xfs_clean_log(xm);
        if (error != 0 && args->recover) {
                /*
                 * Recovery claims the device exclusively and writes to it.
                 * The mount's claim is dropped for that and taken again
                 * before anything is read for the mount.
                 */
                printf("xfs: %s: replaying the %s journal\n", xm->dev->bd_name,
                    xm->native ? "Belka native" : "XFS V4");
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
                printf("xfs: %s: could not verify a clean %s journal%s\n",
                    xm->dev->bd_name, xm->native ? "Belka native" : "XFS V4",
                    args->recover ? "" :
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
        if (!args->rdonly) {
                error = xfs_log_open_min(xm, args->writer ? 0 : 32768);
                if (error != 0) {
                        printf("xfs: %s: could not open the journal for writing (error %d)\n",
                            xm->dev->bd_name, error);
                        goto fail;
                }
                printf("xfs: %s: mounted with the %s%s writer\n", xm->dev->bd_name,
                    args->writer ? "experimental " : "", xm->native ? "Belka native" : "XFS V4");
        }

        mutex_init(&xm->lock, "xfs inodes");
        vfsp->vfs_bsize = XFS_BLOCK_SIZE;
        vfsp->vfs_data = xm;
        if (xm->log == NULL)
                vfsp->vfs_flag |= VFS_RDONLY;
        else
                vfsp->vfs_flag |= VFS_MAPWRITE;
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
        int error;

        /* The generic layer has purged the name cache and free vnodes. */
        mutex_lock(&xm->lock);
        for (unsigned i = 0; i < XFS_HASH_SIZE; i++) {
                if (xm->inodes[i] != NULL) {
                        mutex_unlock(&xm->lock);
                        return EBUSY;
                }
        }
        mutex_unlock(&xm->lock);
        if (xm->log != NULL) {
                const int orphaned = xm->log->orphaned;

                /* Leave the log dirty when recovery still needs to reclaim an inode. */
                error = xfs_log_close(xm, !orphaned);
                if (error != 0)
                        printf("xfs: %s: could not write a clean journal record (error %d)\n",
                            xm->dev->bd_name, error);
                else if (orphaned)
                        printf("xfs: %s: journal left dirty for orphan recovery\n",
                            xm->dev->bd_name);
        }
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
        sp->f_flag = xm->log == NULL ? ST_RDONLY : 0;
        sp->f_namemax = 255;
        memcpy(sp->f_basetype, "xfs", 4);
        return 0;
}

static int
xfs_check_shutdown_orphans(struct xfs_mount *xm)
{
        const unsigned sectors = XFS_BLOCK_SIZE / xm->dev->bd_secsize;
        const unsigned offset = 2 * xm->sector_size / xm->dev->bd_secsize;

        for (uint32_t ag = 0; ag < xm->agcount; ag++) {
                uint64_t block = (uint64_t)ag * xm->agblocks * sectors + offset;
                struct buf *bp;
                int error = bread(xm->dev, block, xm->sector_size, &bp);

                if (error != 0)
                        return error;
                const unsigned char *p = bp->b_data;

                if (xfs_be32(p) != XFS_AGI_MAGIC || xfs_be32(p + 8) != ag)
                        error = EIO;
                for (unsigned i = 0; error == 0 && i < XFS_AGI_BUCKETS; i++)
                        if (xfs_be32(p + XFS_AGI_UNLINK + i * 4) != UINT32_MAX)
                                error = EBUSY;
                brelse(bp);
                if (error != 0)
                        return error;
        }
        return 0;
}

static int
xfs_sync(struct vfs *vfsp, struct cred *cr __unused)
{
        struct xfs_mount *xm = vfsp->vfs_data;
        int error;

        if (xm->log == NULL)
                return 0;
        error = vn_flush_vfs(vfsp);
        if (!vfs_shutting_down)
                return error;
        if (error == 0) {
                /* Shutdown keeps the mount and its vnodes alive until poweroff. */
                mutex_lock(&xm->log->lock);
                error = xfs_check_shutdown_orphans(xm);
                if (error == 0)
                        error = xfs_log_mark_clean(xm);
                mutex_unlock(&xm->log->lock);
        }
        if (error != 0)
                printf("xfs: %s: could not mark the shutdown journal clean (error %d)\n",
                    xm->dev->bd_name, error);
        return error;
}

const struct vfsops xfs_vfsops = {
        xfs_mountfs, xfs_unmount, xfs_root, xfs_statvfs, xfs_sync
};

static int
xfs_open(struct vnode **vpp, int flags, struct cred *cr __unused)
{
        const struct xfs_inode *ip = (*vpp)->v_data;

        /*
         * Device nodes name a device without reaching it: Belka opens
         * devices through devfs, and fifofs stands in for FIFOs.
         */
        if ((*vpp)->v_type == VCHR || (*vpp)->v_type == VBLK)
                return ENXIO;
        if ((flags & FWRITE) != 0 && ip->mount->log == NULL)
                return EROFS;
        return 0;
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

        /*
         * Writing a FIFO or device changes no file system state. A writer
         * mount refuses the unwritten mutations in their own operations.
         */
        if ((mode & VWRITE) != 0 && ip->mount->log == NULL &&
            (vp->v_type == VREG || vp->v_type == VDIR || vp->v_type == VLNK))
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

#define XFS_READ_CLUSTER (1024 * 1024 / PAGESIZE)
#define XFS_RA_WINDOWS  2               /* clusters read ahead of the reader */
#define XFS_READ_DEFAULT (64 * 1024 / PAGESIZE)
#define XFS_RA_SHIFT    3
#define XFS_RA_MASK     ((1U << XFS_RA_SHIFT) - 1)
#define XFS_RA_MAX      7

/*
 * Pages per cluster. blkdev_strategy() splits a cluster into the disk's
 * own requests and starts them together, so the disk's limit does not
 * bound it; a disk without a separate read limit (one request at a
 * time) gets a smaller one.
 */
static size_t
read_cluster_limit(const struct blkdev *dev)
{
        return dev->bd_maxread != 0 ? XFS_READ_CLUSTER : XFS_READ_DEFAULT;
}

/*
 * Fill consecutive cold pages with one device request. A competing
 * reader or memory pressure can shorten the run. A failed request
 * leaves the first page busy so the caller can retry it on its own.
 */
static int
read_cluster(struct xfs_inode *ip, struct page *first, uint64_t fsb, uint32_t limit)
{
        struct page *pages[XFS_READ_CLUSTER] = { first };
        unsigned char *buf = NULL;
        uint32_t count = 1;
        size_t bytes;
        int error = ENOMEM;

        while (count < limit) {
                pages[count] = page_trycreate(ip->vp, first->p_index + count);
                if (pages[count] == NULL)
                        break;
                count++;
        }
        if (count == 1)
                return 0;
        bytes = (size_t)count * PAGESIZE;
        buf = kmem_alloc(bytes, KM_NOSLEEP);
        if (buf != NULL) {
                error = xfs_read_blocks(ip->mount, fsb, count, buf);
                if (error == 0) {
                        for (uint32_t i = 0; i < count; i++) {
                                uint64_t valid = (uint64_t)ip->attr.va_size -
                                    pages[i]->p_index * PAGESIZE;
                                size_t n = valid < PAGESIZE ? (size_t)valid : PAGESIZE;
                                unsigned char *dst = page_to_kva(pages[i]);

                                memcpy(dst, buf + (size_t)i * PAGESIZE, n);
                                memset(dst + n, 0, PAGESIZE - n);
                        }
                }
                kmem_free(buf, bytes);
        }
        for (uint32_t i = 1; i < count; i++) {
                if (error == 0) {
                        page_unbusy(pages[i]);
                        page_rele(pages[i]);
                } else {
                        page_abort(pages[i]);
                }
        }
        return error == 0;
}

/*
 * Read-ahead started and left: a run of new busy pages, held, filled
 * when the transfer ends (on the biodone thread) and let go together.
 * Nothing else is touched then: a truncation or the vnode's teardown
 * waits for busy pages, so the vnode outlives the transfer.
 */
struct xfs_ra {
        uint32_t        count;
        unsigned char   *data;
        struct buf      b;
        struct page     *pages[XFS_READ_CLUSTER];
};

static void
xfs_ra_done(struct buf *bp)
{
        struct xfs_ra *ra = bp->b_private;
        int error = bp->b_error;

        /*
         * Last page first: a reader waiting on the first page wakes with
         * the whole run settled.
         */
        for (uint32_t i = ra->count; i-- > 0;) {
                if (error == 0) {
                        memcpy(page_to_kva(ra->pages[i]),
                            ra->data + (size_t)i * PAGESIZE, PAGESIZE);
                        page_unbusy_rele(ra->pages[i]);
                } else {
                        page_abort(ra->pages[i]);
                }
        }
        kmem_free(ra->data, (size_t)ra->count * PAGESIZE);
        kmem_free(ra, sizeof(*ra));
}

/*
 * Start reading up to limit pages from page index, whole pages below
 * the end of the file within one written extent, stopping at the first
 * page already cached. Returns the page after the last one asked for,
 * index + 1 if page index is cached already, or index to stop: the end
 * of the file, a hole, or no memory. The caller holds the inode's lock
 * shared.
 */
static uint64_t
xfs_readahead(struct xfs_inode *ip, uint64_t index, uint64_t limit)
{
        uint64_t whole = (uint64_t)ip->attr.va_size / PAGESIZE;
        struct xfs_extent ex;
        struct xfs_ra *ra;
        uint32_t count = 0;

        if (index >= whole)
                return index;
        if (limit > whole - index)
                limit = whole - index;
        if (limit > XFS_READ_CLUSTER)
                limit = XFS_READ_CLUSTER;
        if (xfs_find_extent(ip, index, &ex) != 0 || ex.count == 0 ||
            ex.start > index || ex.unwritten)
                return index;
        if (limit > ex.start + ex.count - index)
                limit = ex.start + ex.count - index;
        if ((ra = kmem_alloc(sizeof(*ra), KM_NOSLEEP)) == NULL)
                return index;
        while (count < limit) {
                ra->pages[count] = page_trycreate(ip->vp, index + count);
                if (ra->pages[count] == NULL)
                        break;
                count++;
        }
        ra->count = count;
        if (count == 0) {
                kmem_free(ra, sizeof(*ra));
                return index + 1;
        }
        if (
            (ra->data = kmem_alloc((size_t)count * PAGESIZE, KM_NOSLEEP)) != NULL) {
                bioinit(&ra->b);
                ra->b.b_iodone = xfs_ra_done;
                ra->b.b_private = ra;
                if (xfs_start_blocks(ip->mount, ex.disk + index - ex.start,
                    count, ra->data, 1, &ra->b) == 0)
                        return index + count;
                kmem_free(ra->data, (size_t)count * PAGESIZE);
        }
        for (uint32_t i = 0; i < count; i++)
                page_abort(ra->pages[i]);
        kmem_free(ra, sizeof(*ra));
        return index;
}

/* Find or fill a page, clustering within the supplied read range. */
static int
getpage_locked(struct vnode *vp, off_t off, uint64_t demand, struct page **ppp)
{
        struct xfs_inode *ip = vp->v_data;
        struct xfs_extent ex;
        struct page *pp;
        uint64_t index;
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
                error = xfs_find_extent(ip, index, &ex);
                if (error == 0 && ex.count != 0 && ex.start <= index &&
                    !ex.unwritten) {
                        uint64_t fsb = ex.disk + index - ex.start;
                        uint64_t remaining = (uint64_t)(ip->attr.va_size - off);
                        uint64_t count = demand < remaining ? demand : remaining;
                        size_t cap = read_cluster_limit(ip->mount->dev);
                        uint64_t limit = ex.start + ex.count - index;

                        count = 1 + ((uint64_t)off % PAGESIZE + count - 1) / PAGESIZE;
                        if (limit > cap)
                                limit = cap;
                        if (limit > count)
                                limit = count;
                        if (limit <= 1 || !read_cluster(ip, pp, fsb, (uint32_t)limit)) {
                                uint64_t valid = (uint64_t)ip->attr.va_size -
                                    index * PAGESIZE;

                                error = xfs_read_block(ip->mount, fsb, buf);
                                if (error == 0 && valid < PAGESIZE)
                                        memset(buf + valid, 0, PAGESIZE - valid);
                        }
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

#define XFS_FAULT_CLUSTER 16    /* pages read around a fault */

/*
 * Pages from..until read ahead, started and left, as far as they go:
 * past cached pages, stopping at a hole, the end of the file, or no
 * memory. The inode's lock is held shared. Where it got to.
 */
static uint64_t
xfs_readahead_range(struct xfs_inode *ip, uint64_t from, uint64_t until)
{
        while (from < until) {
                uint64_t got = xfs_readahead(ip, from, until - from);

                if (got == from)
                        break;
                from = got;
        }
        return from;
}

/*
 * A page for a mapping, held. One not cached has the aligned
 * XFS_FAULT_CLUSTER pages around it read with it, and a fault in the
 * window after the last one's the next clusters read ahead too.
 */
static int
xfs_getpage(struct vnode *vp, off_t off, struct page **ppp,
    struct cred *cr __unused)
{
        struct xfs_inode *ip = vp->v_data;
        int error;

        if (vp->v_type != VREG)
                return ENODEV;
        mraccess(&ip->rwlock);
        if (off >= 0 && off < ip->attr.va_size &&
            (*ppp = page_lookup_nowait(vp, (uint64_t)off / PAGESIZE)) != NULL) {
                mrunlock(&ip->rwlock);
                return 0;
        }
        if (off >= 0 && off < ip->attr.va_size) {
                uint64_t idx = (uint64_t)off / PAGESIZE;
                uint64_t base = idx & ~(uint64_t)(XFS_FAULT_CLUSTER - 1);
                uint64_t end = base + XFS_FAULT_CLUSTER;

                if (base != 0 && base == atomic_load_64(&ip->fault_next)) {
                        uint64_t cap = read_cluster_limit(ip->mount->dev);
                        uint64_t at = atomic_load_64(&ip->ra_end);

                        (void)xfs_readahead_range(ip, base, end);
                        if (at < end || at > end + XFS_RA_WINDOWS * cap)
                                at = end;
                        atomic_swap_64(&ip->ra_end, xfs_readahead_range(ip,
                            at, end + XFS_RA_WINDOWS * cap));
                } else {
                        (void)xfs_readahead_range(ip, base, end);
                }
                atomic_swap_64(&ip->fault_next, end);
        }
        error = getpage_locked(vp, off, 1, ppp);
        mrunlock(&ip->rwlock);
        return error;
}

static int
xfs_read(struct vnode *vp, struct uio *uio, int flags __unused, struct cred *cr __unused)
{
        struct xfs_inode *ip = vp->v_data;
        const off_t start = uio->uio_offset;
        off_t ahead = start;
        uint64_t history, next = 0;
        unsigned streak = 0;
        int error = 0;

        if (vp->v_type == VDIR)
                return EISDIR;
        if (vp->v_type != VREG || start < 0)
                return EINVAL;
        mraccess(&ip->rwlock);
        history = atomic_load_64(&ip->read_ahead);
        /*
         * Follow the next file page across calls. Two consecutive
         * transitions earn a two-page window, then double it up to
         * the device's cluster limit. A different page resets it.
         */
        if (uio->uio_resid >= (ssize_t)PAGESIZE && start < ip->attr.va_size &&
            history >> XFS_RA_SHIFT == (uint64_t)start / PAGESIZE + 1) {
                streak = (unsigned)(history & XFS_RA_MASK);
                if (streak < XFS_RA_MAX)
                        streak++;
                if (streak >= 2) {
                        off_t window = (off_t)PAGESIZE << (streak - 1);
                        off_t cap = (off_t)(read_cluster_limit(ip->mount->dev) * PAGESIZE);
                        off_t available = ip->attr.va_size - start;

                        if (window > cap)
                                window = cap;
                        ahead = start + (window < available ? window : available);
                }
        }
        while (uio->uio_resid > 0 && uio->uio_offset < ip->attr.va_size) {
                off_t remaining = ip->attr.va_size - uio->uio_offset;
                size_t offset = (uint64_t)uio->uio_offset % PAGESIZE;
                size_t n = PAGESIZE - offset;
                uint64_t demand = (uint64_t)uio->uio_resid;
                struct page *pp;

                if (ahead > uio->uio_offset &&
                    (uint64_t)(ahead - uio->uio_offset) > demand)
                        demand = (uint64_t)(ahead - uio->uio_offset);
                if ((error = getpage_locked(vp, uio->uio_offset, demand, &pp)) != 0)
                        break;
                if ((uint64_t)n > (uint64_t)remaining)
                        n = (size_t)remaining;
                if (n > (size_t)uio->uio_resid)
                        n = (size_t)uio->uio_resid;
                error = uiomove((unsigned char *)page_to_kva(pp) + offset, n,
                    UIO_READ, uio);
                page_rele(pp);
                if (error != 0)
                        break;
        }
        /*
         * A sequential reader gets the next XFS_RA_WINDOWS clusters read
         * ahead, started and left, from wherever the last read-ahead
         * reached; a reader out of sequence starts the count again.
         */
        if (error == 0 && streak >= 2) {
                uint64_t cap = read_cluster_limit(ip->mount->dev);
                uint64_t from = ((uint64_t)uio->uio_offset + PAGESIZE - 1) / PAGESIZE;
                uint64_t until = from + XFS_RA_WINDOWS * cap;
                uint64_t at = atomic_load_64(&ip->ra_end);

                if (at < from || at > until)
                        at = from;
                while (at < until) {
                        uint64_t got = xfs_readahead(ip, at, until - at);

                        if (got == at)
                                break;
                        at = got;
                }
                atomic_swap_64(&ip->ra_end, at);
        } else if (error == 0) {
                atomic_swap_64(&ip->ra_end, 0);
        }
        /* Record completed reads without replacing a concurrent reader's hint. */
        if (error == 0 && uio->uio_offset - start >= (off_t)PAGESIZE)
                next = (((uint64_t)uio->uio_offset / PAGESIZE + 1) << XFS_RA_SHIFT) |
                    streak;
        if (next != history)
                (void)atomic_cas_64(&ip->read_ahead, history, next);
        mrunlock(&ip->rwlock);
        return error;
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

/*
 * The last reference to a file with no links: free it on disk, then drop
 * it from core. Nothing can find it by name meanwhile.
 */
static int
xfs_inactive(struct vnode *vp, struct cred *cr __unused)
{
        struct xfs_inode *ip = vp->v_data;
        struct xfs_mount *xm = ip->mount;
        struct xfs_inode **link;
        int error;

        if (vp->v_count != 0 || ip->attr.va_nlink != 0 || xm->log == NULL)
                return VN_INACTIVE_CACHE;
        if ((error = xfs_free_unlinked(ip)) != 0) {
                mutex_lock(&xm->log->lock);
                xm->log->orphaned = 1;
                mutex_unlock(&xm->log->lock);
                printf("xfs: %s: inode %ju stays on its unlinked list (error %d)\n",
                    xm->dev->bd_name, (uintmax_t)ip->attr.va_nodeid, error);
        }
        mutex_lock(&xm->lock);
        if (vp->v_count != 0) {
                mutex_unlock(&xm->lock);
                return VN_INACTIVE_CACHE;
        }
        for (link = &xm->inodes[inode_hash(ip->attr.va_nodeid)]; *link != ip;
            link = &(*link)->next)
                ;
        *link = ip->next;
        vp->v_data = NULL;
        mutex_unlock(&xm->lock);
        xfs_free_inode(ip);
        return VN_INACTIVE_NOCACHE;
}

/*
 * Write back the pages shared mappings dirtied. Every other change is
 * durable when its call returns.
 */
static int
xfs_putpage(struct vnode *vp, int flags __unused, struct cred *cr __unused)
{
        struct xfs_inode *ip = vp->v_data;
        int error;

        if (vp->v_type != VREG || ip == NULL)
                return 0;
        mrupdate(&ip->rwlock);
        error = xfs_flush_pages(ip);
        mrunlock(&ip->rwlock);
        return error;
}

static int
xfs_fsync(struct vnode *vp, struct cred *cr)
{
        return xfs_putpage(vp, 0, cr);
}

static int
xfs_write(struct vnode *vp, struct uio *uio, int flags, struct cred *cr)
{
        if (vp->v_type == VDIR)
                return EISDIR;
        if (vp->v_type != VREG)
                return EINVAL;
        return xfs_write_inode(vp->v_data, uio, flags, cr);
}

static int
xfs_setattr(struct vnode *vp, struct vattr *va, struct cred *cr __unused)
{
        return xfs_setattr_inode(vp->v_data, va);
}

static int
xfs_create(struct vnode *dvp, const char *name, struct vattr *va, int excl,
    struct vnode **vpp, struct cred *cr)
{
        struct xfs_inode *dp = dvp->v_data;
        uint64_t ino = 0;
        int error;

        if (dp->mount->log == NULL)
                return EROFS;
        if (va->va_type != VREG)
                return EOPNOTSUPP;
        error = xfs_create_inode(dp, name, va, &ino);
        if (error == EEXIST && excl != EXCL) {
                if ((error = xfs_lookup(dvp, name, vpp, cr)) == 0 &&
                    (*vpp)->v_type == VDIR) {
                        VN_RELE(*vpp);
                        error = EISDIR;
                }
                return error;
        }
        if (error == 0)
                error = xfs_vget(dp->mount, ino, vpp);
        return error;
}

static int
xfs_remove(struct vnode *dvp, const char *name, struct cred *cr)
{
        struct xfs_inode *dp = dvp->v_data;
        struct vnode *vp;
        int error;

        if (dp->mount->log == NULL)
                return EROFS;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
                return EINVAL;
        if ((error = xfs_lookup(dvp, name, &vp, cr)) != 0)
                return error;
        error = xfs_remove_inode(dp, name, vp->v_data);
        VN_RELE(vp);
        return error;
}

static int
xfs_rmdir(struct vnode *dvp, const char *name, struct cred *cr)
{
        struct xfs_inode *dp = dvp->v_data;
        struct vnode *vp;
        int error;

        if (dp->mount->log == NULL)
                return EROFS;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
                return EINVAL;
        if ((error = xfs_lookup(dvp, name, &vp, cr)) != 0)
                return error;
        if (vp->v_type != VDIR)
                error = ENOTDIR;
        else if ((vp->v_flag & VROOT) != 0 || vp->v_vfsmountedhere != NULL)
                error = EBUSY;
        else
                error = xfs_rmdir_inode(dp, name, vp->v_data);
        VN_RELE(vp);
        return error;
}

static int
xfs_link(struct vnode *dvp, struct vnode *vp, const char *name, struct cred *cr __unused)
{
        struct xfs_inode *dp = dvp->v_data;

        if (dp->mount->log == NULL)
                return EROFS;
        if (vp->v_vfsp != dvp->v_vfsp)
                return EXDEV;
        return xfs_link_inode(dp, name, vp->v_data);
}

/*
 * Rename snm in sdvp to tnm in tdvp. The names are looked up again here;
 * xfs_rename_inode checks under its locks that they still name the same
 * files.
 */
static int
xfs_rename(struct vnode *sdvp, const char *snm, struct vnode *tdvp, const char *tnm,
    struct cred *cr)
{
        struct xfs_inode *sdp = sdvp->v_data;
        struct vnode *svp, *tvp = NULL;
        int error;

        if (sdp->mount->log == NULL)
                return EROFS;
        if (tdvp->v_vfsp != sdvp->v_vfsp)
                return EXDEV;
        if (strcmp(snm, ".") == 0 || strcmp(snm, "..") == 0 || strcmp(tnm, ".") == 0 ||
            strcmp(tnm, "..") == 0)
                return EINVAL;
        if ((error = xfs_lookup(sdvp, snm, &svp, cr)) != 0)
                return error;
        error = xfs_lookup(tdvp, tnm, &tvp, cr);
        if (error == ENOENT) {
                tvp = NULL;
                error = 0;
        }
        if (error != 0)
                goto out;
        /* Two names for the same file: nothing to do. */
        if (tvp == svp)
                goto out;
        if ((svp->v_flag & VROOT) != 0 || svp->v_vfsmountedhere != NULL ||
            (tvp != NULL && ((tvp->v_flag & VROOT) != 0 || tvp->v_vfsmountedhere != NULL)))
                error = EBUSY;
        else
                error = xfs_rename_inode(sdp, snm, svp->v_data, tdvp->v_data, tnm,
                    tvp != NULL ? tvp->v_data : NULL);
out:
        if (tvp != NULL)
                VN_RELE(tvp);
        VN_RELE(svp);
        return error;
}

static int
xfs_mkdir(struct vnode *dvp, const char *name, struct vattr *va, struct vnode **vpp,
    struct cred *cr __unused)
{
        struct xfs_inode *dp = dvp->v_data;
        uint64_t ino = 0;
        int error;

        if (dp->mount->log == NULL)
                return EROFS;
        va->va_type = VDIR;
        error = xfs_create_inode(dp, name, va, &ino);
        if (error == 0)
                error = xfs_vget(dp->mount, ino, vpp);
        return error;
}

static int
xfs_symlink(struct vnode *dvp, const char *name, struct vattr *va, const char *target,
    struct cred *cr __unused)
{
        uint64_t ino;

        return xfs_create_symlink(dvp->v_data, name, va, target, &ino);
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
        .vop_rmdir = xfs_rmdir,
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
