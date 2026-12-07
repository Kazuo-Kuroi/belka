/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-06
 * SPDX-License-Identifier: MIT
 */

/*
 * Stage 3 writer transactions on a stock V4 volume. One transaction runs
 * at a time: its checkpoint is durable in the journal before its home
 * metadata is written, and the home writes are durable before the next
 * transaction starts. See doc/design/xfs-v4.md.
 */
#include <sys/blkdev.h>
#include <sys/buf.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/stat.h>
#include <sys/systm.h>
#include <sys/time.h>
#include <sys/vnode.h>

#include <vm/page.h>
#include <vm/pvn.h>

#include "fs/xfs/xfs.h"

/* A stock V4 timestamp holds signed 32-bit seconds. */
static int
time_fits(const struct timespec *ts)
{
        return ts->tv_sec >= INT32_MIN && ts->tv_sec <= INT32_MAX &&
            ts->tv_nsec >= 0 && ts->tv_nsec < 1000000000;
}

static void
store_be16(unsigned char *p, uint16_t value)
{
        p[0] = (unsigned char)(value >> 8);
        p[1] = (unsigned char)value;
}

static void
store_be32(unsigned char *p, uint32_t value)
{
        store_be16(p, (uint16_t)(value >> 16));
        store_be16(p + 2, (uint16_t)value);
}

static void
store_time(unsigned char *p, const struct timespec *ts)
{
        store_be32(p, (uint32_t)(int32_t)ts->tv_sec);
        store_be32(p + 4, (uint32_t)ts->tv_nsec);
}

/*
 * Commit a new inode core: log it as an inode item, then write it home.
 * The caller holds the log lock. The flush counter is logged as it stands
 * at home, so replay never takes the logged core for an older one.
 */
static int
commit_inode_core(struct xfs_mount *xm, uint64_t ino, const struct xfs_inode_addr *a,
    const unsigned char *disk)
{
        unsigned char format[XFS_LOG_INODE_FORMAT], core[XFS_DINODE_CORE];
        const struct xfs_log_vector vectors[] = {
                { format, sizeof(format) }, { core, sizeof(core) }
        };
        const unsigned ss = xm->dev->bd_secsize;
        struct buf *bp;
        int error;

        if (xfs_log_encode_inode(format, sizeof(format), ino, a->cluster,
            a->cluster_blocks, a->cluster_offset) < 0)
                return EINVAL;
        xfs_log_swap_core(core, disk);
        if ((error = xfs_log_commit(xm, vectors, 2)) != 0)
                return error;
        /* The checkpoint is durable; a failure from here on needs recovery. */
        error = bread(xm->dev, a->bno * (XFS_BLOCK_SIZE / ss), XFS_BLOCK_SIZE, &bp);
        if (error == 0) {
                memcpy((unsigned char *)bp->b_data + a->offset, disk, XFS_DINODE_CORE);
                error = bwrite(bp);
        }
        if (error == 0)
                error = blkdev_flush(xm->dev);
        if (error != 0) {
                xm->log->failed = 1;
                printf("xfs: %s: home write failed (error %d); "
                    "the journal holds the change\n", xm->dev->bd_name, error);
        }
        return error;
}

/*
 * Truncation. A shrink commits the new size first, then frees the blocks
 * past the end one extent at a time; a crash between leaves blocks past
 * the end, which a stock volume allows. A grow first frees any blocks past
 * the old end and zeroes the rest of the old last block, then commits the
 * size, so the new range reads as zeros. Each free is one transaction: the
 * inode with its extent list and the free-space changes of xfs_alloc.c.
 */
#define DIFLAG_IMMUTABLE 0x0008
#define DIFLAG_APPEND 0x0010
/* The inode's three vectors, and a format and up to 16 runs per buffer. */
#define FREE_VECTORS (3 + (XFS_ALLOC_BLOCKS + 3) * 17)

/* One free: the inode and the group's free space. */
struct free_trans {
        struct xfs_alloc_trans alloc;
        struct xfs_log_vector vectors[FREE_VECTORS];
        unsigned char format[XFS_LOG_INODE_FORMAT], core[XFS_DINODE_CORE];
        unsigned char disk[XFS_BLOCK_SIZE];     /* the core and literal area */
};

/* Write an inode image home after its checkpoint. */
static int
write_home(struct xfs_mount *xm, uint64_t daddr, unsigned size, unsigned offset,
    const unsigned char *src, unsigned length)
{
        const unsigned ss = xm->dev->bd_secsize;
        struct buf *bp;
        int error = bread(xm->dev, daddr * XFS_LOG_BASIC / ss, size, &bp);

        if (error != 0)
                return error;
        memcpy((unsigned char *)bp->b_data + offset, src, length);
        return bwrite(bp);
}

static void
home_failed(struct xfs_mount *xm, int error)
{
        xm->log->failed = 1;
        printf("xfs: %s: home write failed (error %d); "
            "the journal holds the change\n", xm->dev->bd_name, error);
}

/*
 * Commit the vectors gathered so far with the free-space changes, then
 * write the free space home. The caller writes anything else home before
 * the flush that ends the transaction.
 */
static int
commit_alloc(struct xfs_mount *xm, struct xfs_alloc_trans *t, struct xfs_log_vector *v,
    size_t count, size_t payload)
{
        int error = xfs_alloc_log(t, v, FREE_VECTORS, &count, &payload);

        if (error == 0 && payload > xm->log->record_size)
                error = EOPNOTSUPP;
        if (error == 0)
                error = xfs_log_commit(xm, v, count);
        return error;
}

/* Free an extent with nothing else in the transaction. */
int
xfs_free_extent(struct xfs_mount *xm, uint64_t fsb, uint32_t length)
{
        struct free_trans *t;
        int error;

        if (xm->log == NULL)
                return EROFS;
        t = kmem_alloc(sizeof(*t), KM_SLEEP);
        mutex_lock(&xm->log->lock);
        error = xfs_alloc_begin(&t->alloc, xm, (uint32_t)(fsb >> xm->ag_shift));
        if (error == 0)
                error = xfs_alloc_free(&t->alloc,
                    (uint32_t)(fsb & ((UINT64_C(1) << xm->ag_shift) - 1)), length);
        if (error == 0)
                error = commit_alloc(xm, &t->alloc, t->vectors, 0, XFS_LOG_CHECKPOINT_OVERHEAD);
        if (error == 0) {
                /* The checkpoint is durable; a failure from here on needs recovery. */
                error = xfs_alloc_write_home(&t->alloc);
                if (error == 0)
                        error = blkdev_flush(xm->dev);
                if (error != 0)
                        home_failed(xm, error);
        }
        mutex_unlock(&xm->log->lock);
        kmem_free(t, sizeof(*t));
        return error;
}

/*
 * Allocate between minlen and maxlen blocks in the group of hint, at hint
 * when possible, as one transaction. Nothing records an owner: callers
 * that keep the blocks log their owner in the same transaction instead.
 */
int
xfs_alloc_extent(struct xfs_mount *xm, uint64_t hint, uint32_t minlen, uint32_t maxlen,
    uint64_t *fsb, uint32_t *length)
{
        const uint32_t ag = (uint32_t)(hint >> xm->ag_shift);
        const uint32_t mask = (uint32_t)((UINT64_C(1) << xm->ag_shift) - 1);
        struct free_trans *t;
        uint32_t agb = 0;
        int error;

        if (xm->log == NULL)
                return EROFS;
        t = kmem_alloc(sizeof(*t), KM_SLEEP);
        mutex_lock(&xm->log->lock);
        error = xfs_alloc_begin(&t->alloc, xm, ag);
        if (error == 0)
                error = xfs_alloc_alloc(&t->alloc, (uint32_t)hint & mask, minlen, maxlen,
                    &agb, length);
        if (error == 0)
                error = commit_alloc(xm, &t->alloc, t->vectors, 0, XFS_LOG_CHECKPOINT_OVERHEAD);
        if (error == 0) {
                error = xfs_alloc_write_home(&t->alloc);
                if (error == 0)
                        error = blkdev_flush(xm->dev);
                if (error != 0)
                        home_failed(xm, error);
                /* The checkpoint is durable: the blocks are taken either way. */
                *fsb = (uint64_t)ag << xm->ag_shift | agb;
        }
        mutex_unlock(&xm->log->lock);
        kmem_free(t, sizeof(*t));
        return error;
}

/*
 * Free the last extent of the fork in t->disk past block keep, or its
 * part past keep, in one transaction. The home inode in t->disk is
 * updated to match only when it commits.
 */
static int
free_last_extent(struct xfs_mount *xm, uint64_t ino, const struct xfs_inode_addr *a,
    struct free_trans *t, uint64_t keep)
{
        const unsigned fs_basic = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        unsigned char *disk = t->disk;
        unsigned nextents = xfs_be32(disk + 76);
        unsigned char *rec = disk + XFS_INODE_CORE + 16 * (nextents - 1);
        struct xfs_log_vector *vectors = t->vectors;
        unsigned char saved[16];
        struct xfs_extent ex;
        uint64_t fsb, nblocks = xfs_be64(disk + 64);
        uint32_t ag, length;
        size_t count = 0, payload;
        int error, bytes;

        xfs_decode_extent(rec, &ex);
        if (ex.count == 0 || ex.start + ex.count <= keep)
                return EIO;
        if (ex.start >= keep) {
                fsb = ex.disk;
                length = ex.count;
        } else {
                fsb = ex.disk + (keep - ex.start);
                length = (uint32_t)(ex.start + ex.count - keep);
        }
        ag = (uint32_t)(fsb >> xm->ag_shift);
        if (length > nblocks)
                return EIO;
        if ((error = xfs_alloc_begin(&t->alloc, xm, ag)) != 0 ||
            (error = xfs_alloc_free(&t->alloc,
                (uint32_t)(fsb & ((UINT64_C(1) << xm->ag_shift) - 1)), length)) != 0)
                return error;

        memcpy(saved, rec, sizeof(saved));
        if (ex.start >= keep) {
                memset(rec, 0, 16);
                nextents--;
        } else {
                uint32_t lo = xfs_be32(rec + 12);

                store_be32(rec + 12, (lo & ~UINT32_C(0x1fffff)) | (uint32_t)(keep - ex.start));
        }
        bytes = xfs_log_encode_inode_extents(t->format, sizeof(t->format), ino,
            a->cluster, a->cluster_blocks, a->cluster_offset, nextents * 16);
        if (bytes < 0) {
                memcpy(rec, saved, sizeof(saved));
                return EINVAL;
        }
        store_be32(disk + 76, nextents);
        store_be32(disk + 64, (uint32_t)((nblocks - length) >> 32));
        store_be32(disk + 68, (uint32_t)(nblocks - length));
        xfs_log_swap_core(t->core, disk);
        vectors[count++] = (struct xfs_log_vector){ t->format, (size_t)bytes };
        vectors[count++] = (struct xfs_log_vector){ t->core, XFS_DINODE_CORE };
        payload = XFS_LOG_CHECKPOINT_OVERHEAD + 2 * XFS_LOG_OP_SIZE + (size_t)bytes +
            XFS_DINODE_CORE;
        if (nextents != 0) {
                vectors[count++] = (struct xfs_log_vector){ disk + XFS_INODE_CORE,
                        nextents * 16u };
                payload += XFS_LOG_OP_SIZE + nextents * 16u;
        }
        if ((error = commit_alloc(xm, &t->alloc, vectors, count, payload)) != 0) {
                /* Nothing was published: put the inode image back. */
                store_be32(disk + 76, xfs_be32(disk + 76) + (ex.start >= keep));
                store_be32(disk + 64, (uint32_t)(nblocks >> 32));
                store_be32(disk + 68, (uint32_t)nblocks);
                memcpy(rec, saved, sizeof(saved));
                return error;
        }
        /* The checkpoint is durable; a failure from here on needs recovery. */
        error = write_home(xm, a->bno * fs_basic, XFS_BLOCK_SIZE, a->offset, disk,
            xm->inode_size);
        if (error == 0)
                error = xfs_alloc_write_home(&t->alloc);
        if (error == 0)
                error = blkdev_flush(xm->dev);
        if (error != 0)
                home_failed(xm, error);
        return error;
}

/* Zero a written last block from byte from on; the data is not journalled. */
static int
zero_tail(struct xfs_mount *xm, const unsigned char *disk, unsigned fork_size, uint64_t size)
{
        const struct xfs_fork fork = {
                disk + XFS_INODE_CORE, xfs_be32(disk + 76), (uint16_t)fork_size, XFS_EXTENTS
        };
        const unsigned from = (unsigned)(size % XFS_BLOCK_SIZE);
        const uint64_t lbn = size / XFS_BLOCK_SIZE;
        const unsigned sectors = XFS_BLOCK_SIZE / xm->dev->bd_secsize;
        struct xfs_extent ex;
        unsigned char *block;
        uint64_t fsb = xm->blocks;
        int error;

        if (from == 0)
                return 0;
        if ((error = xfs_fork_extent(xm, &fork, lbn, &ex)) != 0)
                return error;
        if (ex.count == 0 || ex.start > lbn || ex.unwritten)
                return 0;
        fsb = ex.disk + lbn - ex.start;
        block = kmem_alloc(XFS_BLOCK_SIZE, KM_SLEEP);
        error = xfs_read_block(xm, fsb, block);
        if (error == 0) {
                uint64_t ag = fsb >> xm->ag_shift;
                uint64_t bno = ag * xm->agblocks + (fsb & ((UINT64_C(1) << xm->ag_shift) - 1));

                memset(block + from, 0, XFS_BLOCK_SIZE - from);
                error = blkdev_write(xm->dev, bno * sectors, block, sectors);
        }
        if (error == 0)
                error = blkdev_flush(xm->dev);
        kmem_free(block, XFS_BLOCK_SIZE);
        return error;
}

static int
read_home_inode(struct xfs_mount *xm, const struct xfs_inode_addr *a, unsigned char *disk)
{
        struct buf *bp;
        int error = bread(xm->dev, a->bno * (XFS_BLOCK_SIZE / xm->dev->bd_secsize),
            XFS_BLOCK_SIZE, &bp);

        if (error != 0)
                return error;
        memcpy(disk, (const unsigned char *)bp->b_data + a->offset, xm->inode_size);
        brelse(bp);
        return 0;
}

/*
 * Set the size of a regular file. The caller holds the inode's rwlock for
 * update and the log lock. On success the cached size, block count and
 * extent list match the home inode.
 */
static int
truncate_inode(struct xfs_inode *ip, const struct xfs_inode_addr *a, unsigned char *disk,
    uint64_t size, const struct timespec *now)
{
        struct xfs_mount *xm = ip->mount;
        const uint64_t ino = ip->attr.va_nodeid;
        const uint64_t old = xfs_be64(disk + 56);
        const uint64_t low = size < old ? size : old;
        const uint64_t keep = (low + XFS_BLOCK_SIZE - 1) / XFS_BLOCK_SIZE;
        struct free_trans *t;
        unsigned nextents = xfs_be32(disk + 76), pieces = 0;
        int error = 0, sized = 0;

        if (size == old)
                return 0;
        if ((xfs_be16(disk + 90) & (DIFLAG_IMMUTABLE | DIFLAG_APPEND)) != 0)
                return EPERM;
        if (disk[5] != XFS_EXTENTS || ip->format != XFS_EXTENTS)
                return EOPNOTSUPP;
        if (nextents != ip->nextents || nextents > ip->fork_size / 16u ||
            memcmp(disk + XFS_INODE_CORE, ip->fork, nextents * 16u) != 0)
                return EIO;
        for (unsigned i = nextents; i-- > 0;) {
                struct xfs_extent ex;

                xfs_decode_extent(disk + XFS_INODE_CORE + 16 * i, &ex);
                if (ex.start + ex.count <= keep)
                        break;
                pieces++;
        }
        t = kmem_alloc(sizeof(*t), KM_SLEEP);
        memcpy(t->disk, disk, xm->inode_size);

        /* Buffer items name sectors that the device must hold whole. */
        if (pieces != 0 && xm->sector_size != xm->dev->bd_secsize)
                error = EOPNOTSUPP;
        if (error == 0 && size < old) {
                store_be32(t->disk + 56, (uint32_t)(size >> 32));
                store_be32(t->disk + 60, (uint32_t)size);
                store_time(t->disk + 40, now);
                store_time(t->disk + 48, now);
                error = commit_inode_core(xm, ino, a, t->disk);
                if (error == 0) {
                        ip->attr.va_size = (off_t)size;
                        ip->attr.va_mtime = ip->attr.va_ctime = *now;
                        sized = 1;
                }
        }
        while (error == 0 && pieces-- != 0) {
                error = free_last_extent(xm, ino, a, t, keep);
                if (error == 0) {
                        ip->nextents = xfs_be32(t->disk + 76);
                        memcpy(ip->fork, t->disk + XFS_INODE_CORE, ip->fork_size);
                        ip->attr.va_nblocks = xfs_be64(t->disk + 64) * (XFS_BLOCK_SIZE / 512);
                }
        }
        if (error == EOPNOTSUPP && sized) {
                /*
                 * The size is committed. Blocks left past the end are valid
                 * on a stock volume, which may free them later.
                 */
                printf("xfs: %s: inode %ju keeps %u extents past its end; "
                    "freeing them does not fit one transaction yet\n",
                    xm->dev->bd_name, (uintmax_t)ino, pieces + 1);
                error = 0;
        }
        if (error == 0 && size > old) {
                error = zero_tail(xm, t->disk, ip->fork_size, old);
                if (error == 0) {
                        store_be32(t->disk + 56, (uint32_t)(size >> 32));
                        store_be32(t->disk + 60, (uint32_t)size);
                        store_time(t->disk + 40, now);
                        store_time(t->disk + 48, now);
                        error = commit_inode_core(xm, ino, a, t->disk);
                }
                if (error == 0) {
                        ip->attr.va_size = (off_t)size;
                        ip->attr.va_mtime = ip->attr.va_ctime = *now;
                }
        }
        memcpy(disk, t->disk, xm->inode_size);
        kmem_free(t, sizeof(*t));
        return error;
}

#define SETATTR_MASK (AT_MODE | AT_UID | AT_GID | AT_ATIME | AT_MTIME)

/*
 * Change the size, mode, owner, group or times of an inode. Every change
 * sets the change time to now. Times outside the stock range fail with
 * EOVERFLOW before anything changes. A size change runs first, in its own
 * transactions; the other changes follow in one more.
 */
int
xfs_setattr_inode(struct xfs_inode *ip, const struct vattr *va)
{
        struct xfs_mount *xm = ip->mount;
        const uint64_t ino = ip->attr.va_nodeid;
        const int sizing = (va->va_mask & AT_SIZE) != 0;
        unsigned char *disk;
        struct xfs_inode_addr a;
        struct timespec now;
        off_t old = 0;
        int error;

        if (xm->log == NULL)
                return EROFS;
        if (sizing) {
                if (ip->attr.va_type == VDIR)
                        return EISDIR;
                if (ip->attr.va_type != VREG || va->va_size < 0)
                        return EINVAL;
                /* Mapped pages are held; they cannot be cut away. */
                if (ip->vp != NULL && ip->vp->v_nmap != 0)
                        return ETXTBSY;
        }
        gethrestime(&now);
        if (!time_fits(&now) ||
            ((va->va_mask & AT_ATIME) != 0 && !time_fits(&va->va_atime)) ||
            ((va->va_mask & AT_MTIME) != 0 && !time_fits(&va->va_mtime)))
                return EOVERFLOW;
        if ((error = xfs_inode_home(xm, ino, &a)) != 0)
                return error;

        disk = kmem_alloc(xm->inode_size, KM_SLEEP);
        if (sizing)
                mrupdate(&ip->rwlock);
        mutex_lock(&xm->log->lock);
        if ((error = read_home_inode(xm, &a, disk)) != 0)
                goto out;
        if (xfs_be16(disk) != XFS_INODE_MAGIC || disk[4] != 2 ||
            (xfs_be16(disk + 2) & 07777) != ip->attr.va_mode ||
            xfs_be32(disk + 16) != ip->attr.va_nlink ||
            xfs_be64(disk + 56) != (uint64_t)ip->attr.va_size) {
                error = EIO;
                goto out;
        }
        old = ip->attr.va_size;
        if (sizing) {
                error = truncate_inode(ip, &a, disk, (uint64_t)va->va_size, &now);
                if (error != 0 || (va->va_mask & SETATTR_MASK) == 0)
                        goto out;
        }
        if ((va->va_mask & AT_MODE) != 0)
                store_be16(disk + 2, (uint16_t)((xfs_be16(disk + 2) & S_IFMT) |
                    (va->va_mode & 07777)));
        if ((va->va_mask & AT_UID) != 0)
                store_be32(disk + 8, (uint32_t)va->va_uid);
        if ((va->va_mask & AT_GID) != 0)
                store_be32(disk + 12, (uint32_t)va->va_gid);
        if ((va->va_mask & AT_ATIME) != 0)
                store_time(disk + 32, &va->va_atime);
        if ((va->va_mask & AT_MTIME) != 0)
                store_time(disk + 40, &va->va_mtime);
        store_time(disk + 48, &now);
        error = commit_inode_core(xm, ino, &a, disk);
        if (error == 0) {
                if ((va->va_mask & AT_MODE) != 0)
                        ip->attr.va_mode = va->va_mode & 07777;
                if ((va->va_mask & AT_UID) != 0)
                        ip->attr.va_uid = va->va_uid;
                if ((va->va_mask & AT_GID) != 0)
                        ip->attr.va_gid = va->va_gid;
                if ((va->va_mask & AT_ATIME) != 0)
                        ip->attr.va_atime = va->va_atime;
                if ((va->va_mask & AT_MTIME) != 0)
                        ip->attr.va_mtime = va->va_mtime;
                ip->attr.va_ctime = now;
        }
out:
        mutex_unlock(&xm->log->lock);
        if (sizing) {
                /* Drop cached pages from the old or new last page on. */
                if (ip->vp != NULL) {
                        off_t low = old < va->va_size ? old : va->va_size;

                        (void)pvn_trunc(ip->vp, (uint64_t)low / PAGESIZE);
                }
                mrunlock(&ip->rwlock);
        }
        kmem_free(disk, xm->inode_size);
        return error;
}
