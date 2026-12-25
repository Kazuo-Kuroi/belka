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
#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/stat.h>
#include <sys/systm.h>
#include <sys/time.h>
#include <sys/vnode.h>

#include <vm/page.h>
#include <vm/pvn.h>

#include "fs/xfs/xfs.h"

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
store_time(const struct xfs_mount *xm, unsigned char *p, const struct timespec *ts)
{
        uint64_t raw;

        if (xm->native) {
                if (xfs_native_time_pack(ts->tv_sec, ts->tv_nsec, &raw) != 0)
                        panic("xfs: unvalidated native timestamp");
                store_be32(p, (uint32_t)(raw >> 32));
                store_be32(p + 4, (uint32_t)raw);
                return;
        }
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
    const unsigned char *disk, int order_data)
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
        xfs_log_swap_core(core, disk, xm->native);
        if ((error = xfs_log_commit(xm, vectors, 2, order_data)) != 0)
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
/*
 * A format and up to 16 runs per metadata buffer. An inode chunk also
 * contributes a format and one full-buffer vector per cluster block.
 */
#define FREE_VECTORS (3 + (XFS_ALLOC_BLOCKS + 4 + XFS_IALLOC_BLOCKS + XFS_BMAP_BUFS) * 17)

/* One free: the inode and the group's free space. */
struct free_trans {
        struct xfs_alloc_trans alloc;
        struct xfs_bmap bmap;           /* the data fork under edit */
        const unsigned char *block;     /* writeback: one block's data, not the uio's */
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
    size_t count, size_t payload, int order_data)
{
        int error = xfs_alloc_log(t, v, FREE_VECTORS, &count, &payload);

        if (error == 0 && payload > xm->log->record_size)
                error = EOPNOTSUPP;
        if (error == 0)
                error = xfs_log_commit(xm, v, count, order_data);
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
                error = commit_alloc(xm, &t->alloc, t->vectors, 0, XFS_LOG_CHECKPOINT_OVERHEAD, 0);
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
                error = commit_alloc(xm, &t->alloc, t->vectors, 0, XFS_LOG_CHECKPOINT_OVERHEAD, 0);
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
 * Log the inode image in t->disk, its core and extent list, with the
 * free-space changes in t->alloc when alloc is set, then write all of it
 * home. With bmap set, the fork is the one xfs_bmap_plan() laid out in
 * t->disk: a B+tree root is logged as one, with the leaves the plan
 * changed. *durable is set once the checkpoint is in the journal; until
 * then nothing has changed on disk and the caller may put t->disk back.
 */
static int
commit_inode_alloc(struct xfs_mount *xm, uint64_t ino, const struct xfs_inode_addr *a,
    struct free_trans *t, struct xfs_bmap *bmap, int alloc, int order_data,
    int *durable)
{
        const unsigned fs_basic = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        const unsigned nextents = xfs_be32(t->disk + 76);
        const int btree = t->disk[5] == XFS_BTREE;
        const unsigned fork_bytes = !btree ? nextents * 16u : bmap != NULL ?
            bmap->root_bytes : 0;
        struct xfs_log_vector *vectors = t->vectors;
        size_t count = 0, payload;
        int error, bytes;

        *durable = 0;
        if (btree && fork_bytes == 0)
                return EINVAL;
        bytes = xfs_log_encode_inode_fork(t->format, sizeof(t->format), ino, a->cluster,
            a->cluster_blocks, a->cluster_offset, btree ? XFS_ILOG_DBROOT : XFS_ILOG_DEXT,
            fork_bytes);
        if (bytes < 0)
                return EINVAL;
        xfs_log_swap_core(t->core, t->disk, xm->native);
        vectors[count++] = (struct xfs_log_vector){ t->format, (size_t)bytes };
        vectors[count++] = (struct xfs_log_vector){ t->core, XFS_DINODE_CORE };
        payload = XFS_LOG_CHECKPOINT_OVERHEAD + 2 * XFS_LOG_OP_SIZE + (size_t)bytes +
            XFS_DINODE_CORE;
        if (fork_bytes != 0) {
                vectors[count++] = (struct xfs_log_vector){
                        btree ? bmap->root : t->disk + XFS_INODE_CORE, fork_bytes };
                payload += XFS_LOG_OP_SIZE + fork_bytes;
        }
        if (bmap != NULL && (error = xfs_bmap_log(bmap, vectors, &count, &payload)) != 0)
                return error;
        if (alloc)
                error = commit_alloc(xm, &t->alloc, vectors, count, payload, order_data);
        else if (payload > xm->log->record_size)
                error = EOPNOTSUPP;
        else
                error = xfs_log_commit(xm, vectors, count, order_data);
        if (error != 0)
                return error;
        /* The checkpoint is durable; a failure from here on needs recovery. */
        *durable = 1;
        error = write_home(xm, a->bno * fs_basic, XFS_BLOCK_SIZE, a->offset, t->disk,
            xm->inode_size);
        if (error == 0 && bmap != NULL)
                error = xfs_bmap_write_home(bmap);
        if (error == 0 && alloc)
                error = xfs_alloc_write_home(&t->alloc);
        if (error == 0)
                error = blkdev_flush(xm->dev);
        if (error != 0)
                home_failed(xm, error);
        return error;
}

/*
 * Free the last extent of the fork in t->disk past block keep, or its
 * part past keep, in one transaction. The home inode in t->disk is
 * updated to match only when it commits.
 */
static int
free_last_extent(struct xfs_mount *xm, uint64_t ino, const struct xfs_inode_addr *a,
    struct free_trans *t, uint64_t keep, unsigned fork_size)
{
        unsigned char *disk = t->disk;
        unsigned char *saved;
        uint64_t fsb, nblocks = xfs_be64(disk + 64);
        uint32_t length;
        int error, durable = 0, begun = 0;

        if ((error = xfs_bmap_load(&t->bmap, xm, disk, fork_size)) != 0 ||
            (error = xfs_bmap_trim(&t->bmap, keep, &fsb, &length)) != 0)
                goto out;
        if (length > nblocks) {
                error = EIO;
                goto out;
        }
        saved = kmem_alloc(xm->inode_size, KM_SLEEP);
        memcpy(saved, disk, xm->inode_size);
        if ((error = xfs_alloc_begin(&t->alloc, xm, (uint32_t)(fsb >> xm->ag_shift))) == 0)
                begun = 1;
        if (error == 0)
                error = xfs_alloc_free(&t->alloc,
                    (uint32_t)(fsb & ((UINT64_C(1) << xm->ag_shift) - 1)), length);
        if (error == 0) {
                store_be32(disk + 64, (uint32_t)((nblocks - length) >> 32));
                store_be32(disk + 68, (uint32_t)(nblocks - length));
                error = xfs_bmap_plan(&t->bmap, disk, &t->alloc, &begun, fsb);
        }
        if (error == 0)
                error = commit_inode_alloc(xm, ino, a, t, &t->bmap, 1, 0, &durable);
        if (error != 0 && !durable) {
                /* Nothing was published: put the inode image back. */
                memcpy(disk, saved, xm->inode_size);
        }
        kmem_free(saved, xm->inode_size);
out:
        xfs_bmap_release(&t->bmap);
        return error;
}

/*
 * How many extents of the fork in disk, of fork_size bytes, reach past
 * file block keep: *pieces of them, each one free by free_last_extent().
 */
static int
extents_past(struct xfs_mount *xm, struct free_trans *t, const unsigned char *disk,
    unsigned fork_size, uint64_t keep, unsigned *pieces)
{
        int error = xfs_bmap_load(&t->bmap, xm, disk, fork_size);

        *pieces = 0;
        for (unsigned i = t->bmap.n; error == 0 && i-- > 0;) {
                if (t->bmap.rec[i].start + t->bmap.rec[i].count <= keep)
                        break;
                ++*pieces;
        }
        xfs_bmap_release(&t->bmap);
        return error;
}

/* Zero a written last block from byte from on; the data is not journalled. */
static int
zero_tail(struct xfs_mount *xm, const unsigned char *disk, unsigned fork_size, uint64_t size)
{
        const struct xfs_fork fork = {
                disk + XFS_INODE_CORE, xfs_be32(disk + 76), (uint16_t)fork_size, disk[5]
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
        const unsigned nextents = xfs_be32(disk + 76);
        struct free_trans *t;
        unsigned pieces = 0;
        int error = 0, sized = 0;

        if (size == old)
                return 0;
        if ((xfs_be16(disk + 90) & (DIFLAG_IMMUTABLE | DIFLAG_APPEND)) != 0)
                return EPERM;
        if (disk[5] != ip->format || (disk[5] != XFS_EXTENTS && disk[5] != XFS_BTREE))
                return EOPNOTSUPP;
        if (nextents != ip->nextents || (disk[5] == XFS_EXTENTS ?
            nextents > ip->fork_size / 16u ||
            memcmp(disk + XFS_INODE_CORE, ip->fork, nextents * 16u) != 0 :
            memcmp(disk + XFS_INODE_CORE, ip->fork, ip->fork_size) != 0))
                return EIO;
        t = kmem_alloc(sizeof(*t), KM_SLEEP);
        memcpy(t->disk, disk, xm->inode_size);
        error = extents_past(xm, t, disk, ip->fork_size, keep, &pieces);

        /* Buffer items name sectors that the device must hold whole. */
        if (error == 0 && pieces != 0 && xm->sector_size != xm->dev->bd_secsize)
                error = EOPNOTSUPP;
        if (error == 0 && size < old) {
                store_be32(t->disk + 56, (uint32_t)(size >> 32));
                store_be32(t->disk + 60, (uint32_t)size);
                store_time(xm, t->disk + 40, now);
                store_time(xm, t->disk + 48, now);
                error = commit_inode_core(xm, ino, a, t->disk, 0);
                if (error == 0) {
                        ip->attr.va_size = (off_t)size;
                        ip->attr.va_mtime = ip->attr.va_ctime = *now;
                        sized = 1;
                }
        }
        while (error == 0 && pieces-- != 0) {
                error = free_last_extent(xm, ino, a, t, keep, ip->fork_size);
                if (error == 0) {
                        ip->nextents = xfs_be32(t->disk + 76);
                        ip->format = t->disk[5];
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
                        store_time(xm, t->disk + 40, now);
                        store_time(xm, t->disk + 48, now);
                        error = commit_inode_core(xm, ino, a, t->disk, 0);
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
        if (!xfs_time_fits(xm, &now) ||
            ((va->va_mask & AT_ATIME) != 0 && !xfs_time_fits(xm, &va->va_atime)) ||
            ((va->va_mask & AT_MTIME) != 0 && !xfs_time_fits(xm, &va->va_mtime)))
                return EOVERFLOW;
        if ((error = xfs_inode_home(xm, ino, &a)) != 0)
                return error;

        disk = kmem_alloc(xm->inode_size, KM_SLEEP);
        if (sizing) {
                mrupdate(&ip->rwlock);
                /* Truncation drops pages, dirty or not: write them first. */
                if ((error = xfs_flush_pages(ip)) != 0) {
                        mrunlock(&ip->rwlock);
                        kmem_free(disk, xm->inode_size);
                        return error;
                }
        }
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
                store_time(xm, disk + 32, &va->va_atime);
        if ((va->va_mask & AT_MTIME) != 0)
                store_time(xm, disk + 40, &va->va_mtime);
        store_time(xm, disk + 48, &now);
        error = commit_inode_core(xm, ino, &a, disk, 0);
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

/*
 * Writes, synchronously and through the page cache. Data goes straight to
 * its blocks and is flushed before any transaction that makes it part of
 * the file: a new block's allocation and mapping, or a larger size. Data
 * written over mapped blocks is not journalled, as on any stock writer. A
 * hole gets up to WRITE_RUN blocks per transaction, which carries the
 * allocation, the new extent record, the size and the times.
 */
#define WRITE_RUN       (1024 * 1024 / XFS_BLOCK_SIZE)
#define WRITE_IO_BLOCKS (256 * 1024 / XFS_BLOCK_SIZE)
#define WRITE_INFLIGHT  4               /* batches started, not waited for */

static void
encode_extent(unsigned char *p, uint64_t start, uint64_t disk, uint32_t count, int unwritten)
{
        const struct xfs_extent ex = { start, disk, count, unwritten };

        xfs_encode_extent(p, &ex);
}

/* The file's mapping of block lbn in the inode image, or a hole up to next. */
static int
image_extent(struct xfs_inode *ip, const unsigned char *disk, uint64_t lbn,
    struct xfs_extent *ex)
{
        const struct xfs_fork fork = {
                disk + XFS_INODE_CORE, xfs_be32(disk + 76), ip->fork_size, disk[5]
        };

        return xfs_fork_extent(ip->mount, &fork, lbn, ex);
}

/*
 * Copy the next part of uio into the page for file block lbn. A page not
 * yet cached starts as the file reads there: mapped data inside size,
 * else zeros. Stage or write the whole page even after a partial copy.
 */
static int
write_page(struct xfs_inode *ip, struct uio *uio, uint64_t lbn, uint64_t fsb, int mapped,
    uint64_t size, unsigned char *stage)
{
        const size_t offset = (size_t)((uint64_t)uio->uio_offset % PAGESIZE);
        size_t n = PAGESIZE - offset;
        struct page *pp;
        unsigned char *buf;
        int isnew, error = 0;

        if ((ssize_t)n > uio->uio_resid)
                n = (size_t)uio->uio_resid;
        if (ip->vp != NULL) {
                pp = page_lookup_create(ip->vp, lbn, &isnew);
                if (pp == NULL)
                        return ENOMEM;
                buf = page_to_kva(pp);
        } else {
                /* An inode with no vnode, as in the self-tests, has no pages. */
                pp = NULL;
                buf = stage != NULL ? stage : kmem_alloc(PAGESIZE, KM_SLEEP);
                isnew = 1;
        }
        if (isnew) {
                if (mapped && lbn * PAGESIZE < size) {
                        error = xfs_read_block(ip->mount, fsb, buf);
                        if (error == 0 && size - lbn * PAGESIZE < PAGESIZE)
                                memset(buf + (size - lbn * PAGESIZE), 0,
                                    PAGESIZE - (size - lbn * PAGESIZE));
                } else {
                        memset(buf, 0, PAGESIZE);
                }
                if (error != 0) {
                        if (pp != NULL)
                                page_abort(pp);
                        else if (stage == NULL)
                                kmem_free(buf, PAGESIZE);
                        return error;
                }
                if (pp != NULL)
                        page_unbusy(pp);
        }
        error = uiomove(buf + offset, n, UIO_WRITE, uio);
        if (stage != NULL) {
                if (pp != NULL)
                        memcpy(stage, buf, PAGESIZE);
        } else {
                int werror = xfs_write_block(ip->mount, fsb, buf);

                /* A failed write matters more than a short copy. */
                if (werror != 0)
                        error = werror;
        }
        if (pp != NULL)
                page_rele(pp);
        else if (stage == NULL)
                kmem_free(buf, PAGESIZE);
        return error;
}

/* A batch of write_pages(): its staging buffer and its transfer. */
struct write_batch {
        unsigned char   *stage;
        uint32_t        count;          /* blocks; 0 if not started */
        uint32_t        seq;            /* order started */
        struct buf      b;
};

/*
 * Wait for the batch in slot, and count its blocks written if every
 * batch before it was: 0, or its error.
 */
static int
write_batch_wait(struct write_batch *wb, uint32_t *written, int *failed)
{
        int error = 0;

        if (wb->count == 0)
                return 0;
        if ((error = biowait(&wb->b)) != 0)
                *failed = 1;
        else if (!*failed)
                *written += wb->count;
        wb->count = 0;
        return error;
}

/*
 * Submit consecutive pages together. Newly allocated space must be
 * initialized even when a user copy faults. Unwritten extents can keep
 * the unvisited part unwritten instead.
 *
 * Each batch is started and left while the next is staged, up to
 * WRITE_INFLIGHT at once; every one is waited for before returning, so
 * the data is on the device when the caller commits. *written counts
 * the blocks written up to the first batch that failed.
 */
static int
write_pages(struct xfs_inode *ip, struct uio *uio, uint64_t lbn, uint64_t fsb,
    uint32_t count, int mapped, uint64_t size, int zero_rest, uint32_t *written)
{
        const uint32_t capacity = count < WRITE_IO_BLOCKS ? count : WRITE_IO_BLOCKS;
        const size_t bytes = (size_t)capacity * XFS_BLOCK_SIZE;
        struct write_batch *wb;
        uint32_t nslots, slot = 0, staged_total = 0, seq = 0;
        int error = 0, failed = 0;

        *written = 0;
        if (count == 1) {
                error = write_page(ip, uio, lbn, fsb, mapped, size, NULL);
                if (error == 0 || error == EFAULT)
                        *written = 1;
                return error;
        }
        nslots = (count + capacity - 1) / capacity;
        if (nslots > WRITE_INFLIGHT)
                nslots = WRITE_INFLIGHT;
        wb = kmem_zalloc(nslots * sizeof(*wb), KM_SLEEP);
        for (uint32_t i = 0; i < nslots; i++)
                wb[i].stage = kmem_alloc(bytes, KM_SLEEP);
        while (staged_total < count) {
                struct write_batch *w = &wb[slot];
                uint32_t pending = count - staged_total;
                uint32_t batch = pending < capacity ? pending : capacity;
                uint32_t staged = 0;
                int werror;

                /* The slot's last batch first: its buffer is reused. */
                werror = write_batch_wait(w, written, &failed);
                if (werror != 0) {
                        error = werror;
                        break;
                }
                while (staged < batch && error == 0 && uio->uio_resid > 0) {
                        uint32_t i = staged_total + staged;

                        error = write_page(ip, uio, lbn + i, fsb + i, mapped, size,
                            w->stage + (size_t)staged * XFS_BLOCK_SIZE);
                        if (error == 0 || error == EFAULT)
                                staged++;
                }
                if (zero_rest && staged < batch && (error == 0 || error == EFAULT)) {
                        memset(w->stage + (size_t)staged * XFS_BLOCK_SIZE, 0,
                            (size_t)(batch - staged) * XFS_BLOCK_SIZE);
                        staged = batch;
                }
                if (staged != 0) {
                        bioinit(&w->b);
                        werror = xfs_start_blocks(ip->mount, fsb + staged_total,
                            staged, w->stage, 0, &w->b);
                        if (werror != 0) {
                                error = werror;
                                failed = 1;
                                break;
                        }
                        w->count = staged;
                        w->seq = seq++;
                        staged_total += staged;
                }
                if (staged < batch || (error != 0 && error != EFAULT))
                        break;
                slot = (slot + 1) % nslots;
        }
        /* The rest, oldest first, so *written stops at the first failure. */
        for (;;) {
                struct write_batch *oldest = NULL;
                int werror;

                for (uint32_t i = 0; i < nslots; i++)
                        if (wb[i].count != 0 &&
                            (oldest == NULL || wb[i].seq < oldest->seq))
                                oldest = &wb[i];
                if (oldest == NULL)
                        break;
                werror = write_batch_wait(oldest, written, &failed);
                if (werror != 0 && (error == 0 || error == EFAULT))
                        error = werror;
        }
        for (uint32_t i = 0; i < nslots; i++)
                kmem_free(wb[i].stage, bytes);
        kmem_free(wb, nslots * sizeof(*wb));
        return error;
}

/* Bound one allocation or conversion, stopping at the next mapping. */
static uint32_t
write_run_length(const struct uio *uio, uint64_t available)
{
        uint64_t blocks = ((uint64_t)uio->uio_offset % XFS_BLOCK_SIZE +
            (uint64_t)uio->uio_resid + XFS_BLOCK_SIZE - 1) / XFS_BLOCK_SIZE;

        if (blocks > available)
                blocks = available;
        return blocks > WRITE_RUN ? WRITE_RUN : (uint32_t)blocks;
}

/*
 * Allocate up to want blocks for file block lbn: after the extent that
 * ends at lbn when there is one, else near the inode, trying each group
 * from there in turn.
 */
static int
alloc_blocks(struct xfs_inode *ip, const struct xfs_inode_addr *a, struct free_trans *t,
    uint64_t lbn, uint32_t want, uint64_t *fsb, uint32_t *got)
{
        struct xfs_mount *xm = ip->mount;
        const uint64_t mask = (UINT64_C(1) << xm->ag_shift) - 1;
        struct xfs_extent ex = { 0 };
        uint64_t hint;
        uint32_t agb;
        int error;

        hint = (a->bno / xm->agblocks) << xm->ag_shift | a->bno % xm->agblocks;
        if (lbn != 0 && (error = image_extent(ip, t->disk, lbn - 1, &ex)) != 0)
                return error;
        if (lbn != 0 && ex.count != 0 && ex.start + ex.count == lbn && !ex.unwritten)
                hint = ex.disk + ex.count;
        for (uint32_t i = 0; i < xm->agcount; i++) {
                uint32_t ag = (uint32_t)(((hint >> xm->ag_shift) + i) % xm->agcount);

                if ((error = xfs_alloc_begin(&t->alloc, xm, ag)) != 0)
                        return error;
                error = xfs_alloc_alloc(&t->alloc, i == 0 ? (uint32_t)(hint & mask) :
                    UINT32_MAX, 1, want, &agb, got);
                if (error == 0) {
                        *fsb = (uint64_t)ag << xm->ag_shift | agb;
                        return 0;
                }
                if (error != ENOSPC)
                        return error;
        }
        return ENOSPC;
}

static void
set_size_times(const struct xfs_mount *xm, unsigned char *disk, uint64_t size, const struct timespec *now, int strip)
{
        store_be32(disk + 56, (uint32_t)(size >> 32));
        store_be32(disk + 60, (uint32_t)size);
        store_time(xm, disk + 40, now);
        store_time(xm, disk + 48, now);
        if (strip)
                store_be16(disk + 2, xfs_be16(disk + 2) & (uint16_t)~(S_ISUID | S_ISGID));
}

/* The in-core inode follows a committed image; now, if given, set its times. */
static void
inode_from_image(struct xfs_inode *ip, const unsigned char *disk, const struct timespec *now)
{
        ip->nextents = xfs_be32(disk + 76);
        ip->format = disk[5];
        memcpy(ip->fork, disk + XFS_INODE_CORE, ip->fork_size);
        ip->attr.va_nblocks = xfs_be64(disk + 64) * (XFS_BLOCK_SIZE / 512);
        ip->attr.va_size = (off_t)xfs_be64(disk + 56);
        ip->attr.va_mode = xfs_be16(disk + 2) & 07777;
        if (now != NULL)
                ip->attr.va_mtime = ip->attr.va_ctime = *now;
}

/*
 * Fill a hole at the uio's offset: allocate blocks and lay out the new
 * mapping, write the data into the blocks (zeros past what the uio
 * holds), then order the data as part of committing the mapping, size
 * and times.
 */
static int
write_hole(struct xfs_inode *ip, const struct xfs_inode_addr *a, struct free_trans *t,
    struct uio *uio, uint32_t want, uint64_t size, const struct timespec *now, int strip)
{
        struct xfs_mount *xm = ip->mount;
        const uint64_t lbn = (uint64_t)uio->uio_offset / XFS_BLOCK_SIZE;
        unsigned char *saved = kmem_alloc(xm->inode_size, KM_SLEEP);
        uint64_t fsb, nblocks = xfs_be64(t->disk + 64);
        uint32_t got;
        int error, durable = 0, begun = 1;

        memcpy(saved, t->disk, xm->inode_size);
        error = xfs_bmap_load(&t->bmap, xm, t->disk, ip->fork_size);
        if (error == 0)
                error = alloc_blocks(ip, a, t, lbn, want, &fsb, &got);
        if (error == 0)
                error = xfs_bmap_map(&t->bmap, lbn, fsb, got);
        if (error == 0) {
                store_be32(t->disk + 64, (uint32_t)((nblocks + got) >> 32));
                store_be32(t->disk + 68, (uint32_t)(nblocks + got));
                error = xfs_bmap_plan(&t->bmap, t->disk, &t->alloc, &begun, fsb);
        }
        if (error == 0) {
                if (t->block != NULL) {
                        error = xfs_write_block(xm, fsb, t->block);
                } else {
                        uint32_t written;

                        error = write_pages(ip, uio, lbn, fsb, got, 0, size, 1,
                            &written);
                        if ((uint64_t)uio->uio_offset > size)
                                size = (uint64_t)uio->uio_offset;
                }
        }
        if (error == 0 || error == EFAULT) {
                int e;

                set_size_times(xm, t->disk, size, now, strip);
                e = commit_inode_alloc(xm, ip->attr.va_nodeid, a, t, &t->bmap, 1,
                    1, &durable);
                if (e != 0)
                        error = e;
        }
        xfs_bmap_release(&t->bmap);
        if (durable)
                inode_from_image(ip, t->disk, now);
        else
                memcpy(t->disk, saved, xm->inode_size);
        kmem_free(saved, xm->inode_size);
        return error;
}

/*
 * Write into an unwritten extent at the uio's offset: the data goes into
 * the blocks first (zeros where the uio does not reach, as the extent
 * reads), then one transaction orders the data before marking the blocks
 * written with the size reached and the times.
 */
static int
write_unwritten(struct xfs_inode *ip, const struct xfs_inode_addr *a, struct free_trans *t,
    struct uio *uio, const struct xfs_extent *ex, uint32_t want, uint64_t size,
    const struct timespec *now, int strip)
{
        struct xfs_mount *xm = ip->mount;
        const uint64_t lbn = (uint64_t)uio->uio_offset / XFS_BLOCK_SIZE;
        const uint64_t fsb = ex->disk + (lbn - ex->start);
        unsigned char *saved = kmem_alloc(xm->inode_size, KM_SLEEP);
        uint64_t near = (a->bno / xm->agblocks) << xm->ag_shift | a->bno % xm->agblocks;
        uint32_t written = 0;
        int error = 0, durable = 0, begun = 0;

        memcpy(saved, t->disk, xm->inode_size);
        if (t->block != NULL) {
                error = xfs_write_block(xm, fsb, t->block);
                if (error == 0)
                        written = 1;
        } else {
                error = write_pages(ip, uio, lbn, fsb, want, 0, size, 0, &written);
                if ((uint64_t)uio->uio_offset > size)
                        size = (uint64_t)uio->uio_offset;
        }
        if (written != 0 && (error == 0 || error == EFAULT)) {
                int e = xfs_bmap_load(&t->bmap, xm, t->disk, ip->fork_size);

                if (e == 0)
                        e = xfs_bmap_convert(&t->bmap, lbn, written);
                if (e == 0) {
                        /* A new leaf goes near the leaf it splits from. */
                        if (t->bmap.nleaves != 0)
                                near = t->bmap.leaf[0];
                        e = xfs_bmap_plan(&t->bmap, t->disk, &t->alloc, &begun, near);
                }
                if (e == 0) {
                        set_size_times(xm, t->disk, size, now, strip);
                        e = commit_inode_alloc(xm, ip->attr.va_nodeid, a, t, &t->bmap, begun,
                            1, &durable);
                }
                xfs_bmap_release(&t->bmap);
                if (e != 0)
                        error = e;
        }
        if (durable)
                inode_from_image(ip, t->disk, now);
        else
                memcpy(t->disk, saved, xm->inode_size);
        kmem_free(saved, xm->inode_size);
        return error;
}

/*
 * Write uio to a regular file. The caller holds nothing. Running out of
 * space or past the size limit part way is a short write. The data fork
 * may be an extent list or a B+tree of one level; see xfs_bmap.c.
 */
int
xfs_write_inode(struct xfs_inode *ip, struct uio *uio, int ioflag, struct cred *cr)
{
        struct xfs_mount *xm = ip->mount;
        const uint64_t ino = ip->attr.va_nodeid;
        const ssize_t start = uio->uio_resid;
        struct xfs_inode_addr a;
        struct free_trans *t;
        struct timespec now;
        uint64_t old, size;
        off_t first_offset = uio->uio_offset;
        ssize_t excess = 0;
        int error, strip, dirty = 0;

        if (xm->log == NULL)
                return EROFS;
        if (ip->attr.va_type != VREG)
                return EINVAL;
        if (uio->uio_offset < 0)
                return EINVAL;
        gethrestime(&now);
        if (!xfs_time_fits(xm, &now))
                return EOVERFLOW;
        if ((error = xfs_inode_home(xm, ino, &a)) != 0)
                return error;
        t = kmem_alloc(sizeof(*t), KM_SLEEP);
        t->block = NULL;
        mrupdate(&ip->rwlock);
        /* Pages that a mapping dirtied go first: a failed write drops pages. */
        if ((error = xfs_flush_pages(ip)) != 0) {
                mrunlock(&ip->rwlock);
                kmem_free(t, sizeof(*t));
                return error;
        }
        mutex_lock(&xm->log->lock);
        if ((error = read_home_inode(xm, &a, t->disk)) != 0)
                goto out;
        if (xfs_be16(t->disk) != XFS_INODE_MAGIC || t->disk[4] != 2 ||
            (xfs_be16(t->disk + 2) & 07777) != ip->attr.va_mode ||
            xfs_be64(t->disk + 56) != (uint64_t)ip->attr.va_size ||
            xfs_be32(t->disk + 76) != ip->nextents) {
                error = EIO;
                goto out;
        }
        if ((ioflag & IO_APPEND) != 0)
                uio->uio_offset = ip->attr.va_size;
        first_offset = uio->uio_offset;
        if ((xfs_be16(t->disk + 90) & DIFLAG_IMMUTABLE) != 0 ||
            ((xfs_be16(t->disk + 90) & DIFLAG_APPEND) != 0 &&
            uio->uio_offset != ip->attr.va_size)) {
                error = EPERM;
                goto out;
        }
        if (uio->uio_resid == 0)
                goto out;
        if (uio->uio_offset >= uio->uio_limit) {
                error = EFBIG;
                goto out;
        }
        if (uio->uio_resid > uio->uio_limit - uio->uio_offset) {
                /* Write up to the limit; the rest goes back to the caller unwritten. */
                excess = uio->uio_resid - (ssize_t)(uio->uio_limit - uio->uio_offset);
                uio->uio_resid -= excess;
        }
        if (t->disk[5] != ip->format ||
            (t->disk[5] != XFS_EXTENTS && t->disk[5] != XFS_BTREE)) {
                error = EOPNOTSUPP;
                goto out;
        }
        strip = (ip->attr.va_mode & (S_ISUID | S_ISGID)) != 0 && !CRED_ISROOT(cr);
        old = size = (uint64_t)ip->attr.va_size;

        /*
         * Growing: blocks past the end go first, so that every block the
         * file gains holds data or zeros, and the old last block's tail is
         * zeroed when the write starts past it.
         */
        if ((uint64_t)uio->uio_offset + (uint64_t)uio->uio_resid > old) {
                const uint64_t keep = (old + XFS_BLOCK_SIZE - 1) / XFS_BLOCK_SIZE;
                unsigned pieces = 0;

                error = extents_past(xm, t, t->disk, ip->fork_size, keep, &pieces);
                while (error == 0 && pieces-- != 0) {
                        error = free_last_extent(xm, ino, &a, t, keep, ip->fork_size);
                        if (error == 0)
                                inode_from_image(ip, t->disk, NULL);
                }
                if (error == 0 && (uint64_t)uio->uio_offset > old)
                        error = zero_tail(xm, t->disk, ip->fork_size, old);
                if (error != 0)
                        goto out;
        }
        while (uio->uio_resid > 0) {
                const uint64_t lbn = (uint64_t)uio->uio_offset / XFS_BLOCK_SIZE;
                struct xfs_extent ex;

                if ((error = image_extent(ip, t->disk, lbn, &ex)) != 0)
                        break;
                if (ex.count != 0 && ex.start <= lbn) {
                        uint32_t blocks = write_run_length(uio, ex.start + ex.count - lbn);

                        if (ex.unwritten) {
                                if (dirty && (error = blkdev_flush(xm->dev)) != 0)
                                        break;
                                error = write_unwritten(ip, &a, t, uio, &ex, blocks,
                                    size, &now, strip);
                                size = (uint64_t)ip->attr.va_size;
                                dirty = 0;
                        } else {
                                uint32_t written;

                                error = write_pages(ip, uio, lbn, ex.disk + lbn - ex.start,
                                    blocks, 1, size, 0, &written);
                                dirty = 1;
                                if ((uint64_t)uio->uio_offset > size)
                                        size = (uint64_t)uio->uio_offset;
                        }
                } else {
                        uint32_t blocks = write_run_length(uio,
                            ex.count != 0 ? ex.start - lbn : WRITE_RUN);

                        if (dirty && (error = blkdev_flush(xm->dev)) != 0)
                                break;
                        error = write_hole(ip, &a, t, uio, blocks, size, &now, strip);
                        size = (uint64_t)ip->attr.va_size;
                        dirty = 0;
                }
                if (error != 0)
                        break;
        }
        /*
         * Data over mapped blocks, or a larger size within them, still needs
         * a commit, unless writing failed: then the data may not be there.
         */
        if (dirty && uio->uio_resid + excess != start &&
            (error == 0 || error == ENOSPC || error == EFBIG || error == EFAULT)) {
                int e;

                set_size_times(xm, t->disk, size, &now, strip);
                e = commit_inode_core(xm, ino, &a, t->disk, 1);
                if (e == 0)
                        inode_from_image(ip, t->disk, &now);
                else if (error == 0)
                        error = e;
        }
        if (excess != 0 && error == 0)
                error = EFBIG;
        if (uio->uio_resid + excess != start &&
            (error == ENOSPC || error == EFBIG || error == EFAULT))
                error = 0;
out:
        mutex_unlock(&xm->log->lock);
        uio->uio_resid += excess;
        if (error != 0 && ip->vp != NULL && ip->vp->v_nmap == 0) {
                /* Pages may hold data that never reached the file. */
                (void)pvn_trunc(ip->vp, (uint64_t)first_offset / PAGESIZE);
        }
        mrunlock(&ip->rwlock);
        kmem_free(t, sizeof(*t));
        return error;
}

/*
 * Writeback of the pages that shared mappings dirtied (VOP_PUTPAGE, and
 * before a write or truncation that may drop pages). Each dirty page is
 * taken from every mapping first, so that a later store faults and
 * dirties it again, and copied; the copy goes to the file's block. A
 * written block takes it in place, as an overwrite does. A hole gets a
 * new block, and a block inside an unwritten extent is marked written,
 * each in a transaction as a write's is. The size never changes: a
 * mapping ends at the end of file. One commit orders the writes and
 * records the new times.
 */
static int
writeback_block(struct xfs_inode *ip, const struct xfs_inode_addr *a, struct free_trans *t,
    uint64_t lbn, const struct timespec *now, int *dirty)
{
        struct xfs_mount *xm = ip->mount;
        const uint64_t size = (uint64_t)ip->attr.va_size;
        struct uio uio = {
                NULL, 0, (off_t)(lbn * XFS_BLOCK_SIZE), 0, UIO_NOLIMIT, UIO_SYSSPACE,
                UIO_WRITE
        };
        struct xfs_extent ex;
        int error;

        if (lbn * XFS_BLOCK_SIZE >= size)
                return 0;
        if ((error = image_extent(ip, t->disk, lbn, &ex)) != 0)
                return error;
        if (ex.count != 0 && ex.start <= lbn && !ex.unwritten) {
                *dirty = 1;
                return xfs_write_block(xm, ex.disk + lbn - ex.start, t->block);
        }
        if (ex.count != 0 && ex.start <= lbn)
                return write_unwritten(ip, a, t, &uio, &ex, 1, size, now, 0);
        return write_hole(ip, a, t, &uio, 1, size, now, 0);
}

/* Write back ip's dirty pages. The caller holds ip's rwlock for update. */
int
xfs_flush_pages(struct xfs_inode *ip)
{
        struct xfs_mount *xm = ip->mount;
        struct vnode *vp = ip->vp;
        const uint64_t size = (uint64_t)ip->attr.va_size;
        struct xfs_inode_addr a;
        struct free_trans *t;
        struct timespec now;
        struct page *pp;
        unsigned char *copy;
        uint32_t n;
        int error, wrote = 0, dirty = 0;

        if (vp == NULL || (n = pvn_ndirty(vp)) == 0)
                return 0;
        if (xm->log == NULL)
                return EROFS;
        gethrestime(&now);
        if (!xfs_time_fits(xm, &now))
                return EOVERFLOW;
        if ((error = xfs_inode_home(xm, ip->attr.va_nodeid, &a)) != 0)
                return error;
        t = kmem_alloc(sizeof(*t), KM_SLEEP);
        copy = kmem_alloc(XFS_BLOCK_SIZE, KM_SLEEP);
        t->block = copy;
        mutex_lock(&xm->log->lock);
        if ((error = read_home_inode(xm, &a, t->disk)) == 0 &&
            (xfs_be16(t->disk) != XFS_INODE_MAGIC || t->disk[4] != 2 ||
            xfs_be64(t->disk + 56) != size || xfs_be32(t->disk + 76) != ip->nextents ||
            t->disk[5] != ip->format))
                error = EIO;
        while (error == 0 && n-- != 0 && (pp = pvn_getdirty(vp)) != NULL) {
                /* A page some mapping keeps is written now and again later. */
                const int kept = pvn_unmap(pp) != 0;
                const uint64_t lbn = pp->p_index;

                memcpy(copy, page_to_kva(pp), PAGESIZE);
                if (lbn * PAGESIZE < size && size - lbn * PAGESIZE < PAGESIZE)
                        memset(copy + (size - lbn * PAGESIZE), 0,
                            PAGESIZE - (size - lbn * PAGESIZE));
                error = writeback_block(ip, &a, t, lbn, &now, &dirty);
                if (error == 0) {
                        wrote = 1;
                        if (kept)
                                page_setdirty(pp);
                }
                page_write_done(pp, error);
        }
        if (wrote && error == 0) {
                set_size_times(xm, t->disk, size, &now, 0);
                error = commit_inode_core(xm, ip->attr.va_nodeid, &a, t->disk, dirty);
                if (error == 0)
                        inode_from_image(ip, t->disk, &now);
        }
        mutex_unlock(&xm->log->lock);
        kmem_free(copy, XFS_BLOCK_SIZE);
        kmem_free(t, sizeof(*t));
        return error;
}

/*
 * Namespace changes: create, mkdir, remove, rmdir, link and rename. Each
 * is one transaction over the directories and inodes it changes, built
 * from a directory editor (struct dir_edit, a directory in short or block
 * form) and an inode editor (struct inode_edit, an inode's core and its
 * place on an unlinked list). A short-form directory that must grow past
 * the inode first becomes a block-form directory in a transaction of its
 * own. Directories whose rwlocks are taken together are taken in inode
 * number order; a rename also holds the mount's rename mutex.
 */
#define FT_DIR 2
#define DIR_MAXLINK 0x7fffffffu
#define NULL_AGINO UINT32_MAX
#define DI_NEXT XFS_DINODE_CORE         /* the next-unlinked pointer */

/* A block-form directory's block: where it lives, and its bytes before and after. */
struct dir_block {
        uint64_t fsb, daddr;            /* daddr in basic blocks */
        unsigned char old[XFS_BLOCK_SIZE], data[XFS_BLOCK_SIZE];
        unsigned char format[XFS_BUF_FORMAT_BYTES(XFS_BLOCK_SIZE)];
        unsigned type;                  /* the buffer type to log it with */
        int fresh;
};

/* An inode buffer item for one next-unlinked pointer. */
struct link_item {
        unsigned char format[XFS_BUF_FORMAT_BYTES(XFS_INODE_CLUSTER)];
        unsigned char chunk[XFS_BUF_CHUNK];
};

/* A leaf directory's leaf and the data blocks a transaction reads. */
#define DIR_DATA_SLOTS 6
struct dir_leaf {
        struct dir_block leaf;
        struct dir_block data[DIR_DATA_SLOTS];
        uint64_t lbn[DIR_DATA_SLOTS];
        unsigned ndata;
};

#define DIR_LEAF_LBN    (XFS_DIR_SPACE / XFS_BLOCK_SIZE)
#define DIR_FREE_LBN    (2 * DIR_LEAF_LBN)
#define DIR_LEAF1_MAGIC 0xd2f1
#define DIR_LEAFN_MAGIC 0xd2ff
#define DIR_NODE_MAGIC  0xfebe
#define DIR_FREE_MAGIC  0x58443246
#define DIR_DA_HEADER   16
#define DIR_DA_CAP      ((XFS_BLOCK_SIZE - DIR_DA_HEADER) / 8)
#define DIR_FREE_CAP    ((XFS_BLOCK_SIZE - 16) / 2)
#define DIR_INDEX_SLOTS 6

struct dir_node {
        struct dir_block free;
        struct dir_block index[DIR_INDEX_SLOTS];
        uint32_t lbn[DIR_INDEX_SLOTS];
        unsigned nindex;
};

/* A directory that a transaction changes. */
struct dir_edit {
        struct xfs_inode *dp;
        uint64_t ino;
        struct xfs_inode_addr a;
        unsigned capacity;              /* the short form's room */
        int local;
        int leaf;
        struct dir_leaf *lx;            /* data and index root */
        struct dir_node *nx;            /* node form */
        unsigned char format[XFS_LOG_INODE_FORMAT], core[XFS_DINODE_CORE];
        unsigned char disk[XFS_BLOCK_SIZE];
        struct dir_block block;
};

/* An inode whose core a transaction changes. */
struct inode_edit {
        uint64_t ino;
        struct xfs_inode_addr a;
        int linked;                     /* its next-unlinked pointer changed */
        unsigned ddata;                 /* data fork bytes to log with it */
        unsigned char format[XFS_LOG_INODE_FORMAT], core[XFS_DINODE_CORE];
        unsigned char disk[XFS_BLOCK_SIZE];
        struct link_item link;
};

/* The directory entry file type for a mode. */
static unsigned
entry_type(unsigned mode)
{
        switch (mode & S_IFMT) {
        case S_IFREG:
                return 1;
        case S_IFDIR:
                return 2;
        case S_IFCHR:
                return 3;
        case S_IFBLK:
                return 4;
        case S_IFIFO:
                return 5;
        case S_IFSOCK:
                return 6;
        case S_IFLNK:
                return 7;
        }
        return 0;
}

static int
valid_name(const char *name, size_t len)
{
        if (len == 0 || len > 255 || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
                return EINVAL;
        for (size_t i = 0; i < len; i++)
                if (name[i] == '/')
                        return EINVAL;
        return 0;
}

/*
 * Check a short-form directory's data and find where an entry for name
 * would go: *found if name is there already, else *end, the byte where
 * the entry list ends, and *offset, the block-form offset for a new last
 * entry.
 */
static int
short_dir_scan(const unsigned char *p, size_t size, unsigned ftype, const char *name,
    size_t len, int *found, unsigned *end, unsigned *offset)
{
        unsigned width, cursor, next = 48;

        if (size < 6)
                return EIO;
        width = p[1] != 0 ? 8 : 4;
        if (size < 2 + width)
                return EIO;
        cursor = 2 + width;
        *found = 0;
        for (unsigned i = 0; i < p[0]; i++) {
                const unsigned char *e = p + cursor;
                unsigned elen, off, bytes;

                if (size - cursor < 3)
                        return EIO;
                elen = e[0];
                off = xfs_be16(e + 1);
                bytes = 3 + elen + ftype + width;
                if (elen == 0 || bytes > size - cursor || off < next || (off & 7) != 0)
                        return EIO;
                if (elen == len && memcmp(e + 3, name, len) == 0)
                        *found = 1;
                next = off + ((11 + elen + ftype + 7) & ~7u);
                cursor += bytes;
        }
        if (cursor != size)
                return EIO;
        *end = cursor;
        *offset = next;
        return 0;
}

/* Where name's entry starts in checked short-form data, its length and inode. */
static int
short_dir_find(const unsigned char *p, unsigned ftype, const char *name, size_t len,
    unsigned *at, unsigned *bytes, uint64_t *ino)
{
        const unsigned width = p[1] != 0 ? 8 : 4;
        unsigned cursor = 2 + width;

        for (unsigned i = 0; i < p[0]; i++) {
                const unsigned char *e = p + cursor;
                const unsigned n = 3 + e[0] + ftype + width;

                if (e[0] == len && memcmp(e + 3, name, len) == 0) {
                        const unsigned char *q = e + n - width;

                        *at = cursor;
                        *bytes = n;
                        *ino = width == 8 ? (uint64_t)xfs_be32(q) << 32 | xfs_be32(q + 4) :
                            xfs_be32(q);
                        return 0;
                }
                cursor += n;
        }
        return ENOENT;
}

/*
 * The core of a newly allocated inode, over its free image at home: a
 * regular file in extent format, or a directory with empty local data
 * whose parent is parent.
 */
static int
init_inode(const struct xfs_mount *xm, unsigned char *disk, const struct vattr *va,
    const struct timespec *now, uint64_t parent)
{
        const unsigned inode_size = xm->inode_size;
        const int dir = va->va_type == VDIR;
        const unsigned type = dir ? S_IFDIR : va->va_type == VLNK ? S_IFLNK : S_IFREG;
        uint32_t gen;

        if (xfs_be16(disk) != XFS_INODE_MAGIC || disk[4] != 2 || xfs_be16(disk + 2) != 0)
                return EIO;
        gen = xfs_be32(disk + 92) + 1;
        memset(disk + 2, 0, 28);
        memset(disk + 32, 0, 60);
        memset(disk + XFS_INODE_CORE, 0, inode_size - XFS_INODE_CORE);
        store_be16(disk + 2, (uint16_t)(type | (va->va_mode & 07777)));
        disk[4] = 2;
        disk[5] = dir ? XFS_LOCAL : XFS_EXTENTS;
        store_be32(disk + 8, (uint32_t)va->va_uid);
        store_be32(disk + 12, (uint32_t)va->va_gid);
        store_be32(disk + 16, dir ? 2 : 1);
        store_time(xm, disk + 32, now);
        store_time(xm, disk + 40, now);
        store_time(xm, disk + 48, now);
        disk[83] = XFS_EXTENTS;
        store_be32(disk + 92, gen);
        if (dir) {
                /* No entries, no eight-byte numbers, and the parent. */
                store_be32(disk + 56, 0);
                store_be32(disk + 60, 6);
                store_be32(disk + XFS_INODE_CORE + 2, (uint32_t)parent);
        }
        return 0;
}

/* Log the next-unlinked pointer of the inode image disk at a. */
static int
log_link(struct link_item *l, const struct xfs_inode_addr *a, const unsigned char *disk,
    struct xfs_log_vector *v, size_t *count, size_t *payload)
{
        int bytes = xfs_log_encode_inode_link(l->format, sizeof(l->format), a->cluster,
            a->cluster_blocks, a->cluster_offset);

        if (bytes < 0)
                return EINVAL;
        memcpy(l->chunk, disk, XFS_BUF_CHUNK);
        v[(*count)++] = (struct xfs_log_vector){ l->format, (size_t)bytes };
        v[(*count)++] = (struct xfs_log_vector){ l->chunk, XFS_BUF_CHUNK };
        *payload += 2 * XFS_LOG_OP_SIZE + (size_t)bytes + XFS_BUF_CHUNK;
        return 0;
}

/* Log the 128-byte chunks of the directory block that changed. */
static int
log_dir_block(struct dir_block *db, struct xfs_log_vector *v, size_t *count, size_t *payload)
{
        if (db->fresh) {
                int bytes = xfs_log_encode_full_buffer(db->format, sizeof(db->format), db->daddr,
                    XFS_BLOCK_SIZE / XFS_LOG_BASIC, db->type);

                if (bytes < 0)
                        return EINVAL;
                v[(*count)++] = (struct xfs_log_vector){ db->format, (size_t)bytes };
                v[(*count)++] = (struct xfs_log_vector){ db->data, XFS_BLOCK_SIZE };
                *payload += 2 * XFS_LOG_OP_SIZE + (size_t)bytes + XFS_BLOCK_SIZE;
                return 0;
        }
        return xfs_log_changed_block(db->format, sizeof(db->format), db->daddr, db->type,
            db->old, db->data, v, count, payload);
}

/* Read directory block fsb, of buffer type type, into db. */
static int
dir_read_block(struct xfs_mount *xm, uint64_t fsb, unsigned type, struct dir_block *db)
{
        uint64_t bno;
        int error;

        if ((error = xfs_fsblock(xm, fsb, 1, &bno)) != 0 ||
            (error = xfs_read_block(xm, fsb, db->data)) != 0)
                return error;
        db->fsb = fsb;
        db->daddr = bno * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        db->type = type;
        db->fresh = 0;
        memcpy(db->old, db->data, XFS_BLOCK_SIZE);
        return 0;
}

/* Resolve a directory block through the cached, committed fork. */
static int
dir_map(struct dir_edit *d, uint64_t lbn, uint64_t *fsb)
{
        struct xfs_extent ex;
        int error = xfs_find_extent(d->dp, lbn, &ex);

        if (error != 0)
                return error;
        if (ex.count == 0 || lbn < ex.start)
                return ENOENT;
        if (ex.unwritten || lbn - ex.start >= ex.count)
                return EIO;
        *fsb = ex.disk + (lbn - ex.start);
        return 0;
}

/* The writer edits 4 KiB directory blocks and a node tree of at most one level. */
static int
dir_open(struct dir_edit *d, struct xfs_inode *dp)
{
        struct xfs_mount *xm = dp->mount;
        unsigned char *disk = d->disk, *index, *free;
        uint64_t size, fsb;
        unsigned ndata, magic, count, used = 0;
        int error;

        d->dp = dp;
        d->ino = dp->attr.va_nodeid;
        d->leaf = 0;
        if ((error = xfs_inode_home(xm, d->ino, &d->a)) != 0 ||
            (error = read_home_inode(xm, &d->a, disk)) != 0)
                return error;
        size = xfs_be64(disk + 56);
        if (xfs_be16(disk) != XFS_INODE_MAGIC || disk[4] != 2 ||
            (xfs_be16(disk + 2) & S_IFMT) != S_IFDIR ||
            size != (uint64_t)dp->attr.va_size || xfs_be32(disk + 16) == 0 ||
            disk[5] != dp->format)
                return xfs_be32(disk + 16) == 0 ? ENOENT : EIO;
        d->capacity = disk[82] != 0 ? disk[82] * 8u : xm->inode_size - XFS_INODE_CORE;
        d->local = disk[5] == XFS_LOCAL;
        if (d->local)
                return size > d->capacity ? EIO : 0;
        if ((disk[5] != XFS_EXTENTS && disk[5] != XFS_BTREE) || xm->dir_shift != 0 ||
            size == 0 || size % XFS_BLOCK_SIZE != 0 || size > XFS_DIR_SPACE)
                return EOPNOTSUPP;
        if (xfs_be32(disk + 76) != dp->nextents || dp->nextents == 0 ||
            (disk[5] == XFS_EXTENTS && dp->nextents > d->capacity / 16))
                return EIO;
        ndata = (unsigned)(size / XFS_BLOCK_SIZE);
        if (ndata == 1 && dp->nextents == 1) {
                if ((error = dir_map(d, 0, &fsb)) == 0)
                        error = dir_read_block(xm, fsb, XFS_BLFT_DIR_BLOCK, &d->block);
                if (error != 0)
                        return error;
                return xfs_be32(d->block.data) == 0x58443242 ? 0 : EIO;
        }

        if (d->lx == NULL)
                d->lx = kmem_alloc(sizeof(*d->lx), KM_SLEEP);
        d->lx->ndata = 0;
        if ((error = dir_map(d, DIR_LEAF_LBN, &fsb)) == 0)
                error = dir_read_block(xm, fsb, XFS_BLFT_DIR_LEAF1, &d->lx->leaf);
        if (error != 0)
                return error == ENOENT ? EIO : error;
        index = d->lx->leaf.data;
        magic = xfs_be16(index + 8);
        if (magic == DIR_LEAF1_MAGIC) {
                if (xfs_dir_leaf_count(index, XFS_BLOCK_SIZE) < 0 ||
                    xfs_be32(index + XFS_BLOCK_SIZE - 4) != ndata)
                        return EIO;
                d->leaf = 1;
                return 0;
        }
        if (magic == DIR_NODE_MAGIC) {
                count = xfs_be16(index + 12);
                if (xfs_be16(index + 14) != 1)
                        return EOPNOTSUPP;
                if (count == 0 || count > DIR_DA_CAP || xfs_be64(index) != 0)
                        return EIO;
                for (unsigned i = 0; i < count; i++) {
                        const unsigned char *entry = index + DIR_DA_HEADER + 8 * i;
                        uint32_t child = xfs_be32(entry + 4);

                        if (child <= DIR_LEAF_LBN || child >= DIR_FREE_LBN ||
                            (i != 0 && xfs_be32(entry) < xfs_be32(entry - 8)))
                                return EIO;
                }
                d->lx->leaf.type = XFS_BLFT_DA_NODE;
        } else if (magic == DIR_LEAFN_MAGIC) {
                if (xfs_be64(index) != 0 || xfs_dir_leaf_count(index, XFS_BLOCK_SIZE) < 0)
                        return EIO;
                d->lx->leaf.type = XFS_BLFT_DIR_LEAFN;
        } else {
                return EIO;
        }

        if (ndata > DIR_FREE_CAP)
                return EOPNOTSUPP;
        if (d->nx == NULL)
                d->nx = kmem_alloc(sizeof(*d->nx), KM_SLEEP);
        d->nx->nindex = 0;
        if ((error = dir_map(d, DIR_FREE_LBN, &fsb)) == 0)
                error = dir_read_block(xm, fsb, XFS_BLFT_DIR_FREE, &d->nx->free);
        if (error != 0)
                return error == ENOENT ? EIO : error;
        free = d->nx->free.data;
        if (xfs_be32(free) != DIR_FREE_MAGIC || xfs_be32(free + 4) != 0 ||
            xfs_be32(free + 8) != ndata || xfs_be16(free + 16) == 0xffff)
                return EIO;
        for (unsigned i = 0; i < ndata; i++) {
                unsigned best = xfs_be16(free + 16 + 2 * i);

                if (best != 0xffff && best > XFS_BLOCK_SIZE - 16)
                        return EIO;
                used += best != 0xffff;
        }
        if (used != xfs_be32(free + 12))
                return EIO;
        d->leaf = 1;
        return 0;
}

static void
dir_close(struct dir_edit *d)
{
        if (d->lx != NULL)
                kmem_free(d->lx, sizeof(*d->lx));
        d->lx = NULL;
        if (d->nx != NULL)
                kmem_free(d->nx, sizeof(*d->nx));
        d->nx = NULL;
}


static unsigned char *
dir_fork(struct dir_edit *d)
{
        return d->disk + XFS_INODE_CORE;
}

static uint64_t
dir_size(const struct dir_edit *d)
{
        return xfs_be64(d->disk + 56);
}

static void
dir_set_size(struct dir_edit *d, uint64_t size)
{
        store_be32(d->disk + 56, (uint32_t)(size >> 32));
        store_be32(d->disk + 60, (uint32_t)size);
}

/* Data block lbn of leaf directory d, read once per transaction. */
static int
dir_data(struct dir_edit *d, uint64_t lbn, struct dir_block **dbp)
{
        struct dir_leaf *lx = d->lx;
        uint64_t fsb;
        int error;

        for (unsigned i = 0; i < lx->ndata; i++) {
                if (lx->lbn[i] == lbn) {
                        *dbp = &lx->data[i];
                        return 0;
                }
        }
        if (lx->ndata == DIR_DATA_SLOTS || lbn >= dir_size(d) / XFS_BLOCK_SIZE)
                return EIO;
        if ((error = dir_map(d, lbn, &fsb)) != 0 ||
            (error = dir_read_block(d->dp->mount, fsb, XFS_BLFT_DIR_DATA,
            &lx->data[lx->ndata])) != 0)
                return error;
        if (xfs_be32(lx->data[lx->ndata].data) != 0x58443244)
                return EIO;
        lx->lbn[lx->ndata] = lbn;
        *dbp = &lx->data[lx->ndata++];
        return 0;
}

/* The first child whose upper hash bound covers hash, or the last child. */
static unsigned
node_slot(const unsigned char *root, uint32_t hash)
{
        unsigned first = 0, last = xfs_be16(root + 12) - 1;

        while (first < last) {
                unsigned mid = first + (last - first) / 2;

                if (xfs_be32(root + DIR_DA_HEADER + 8 * mid) < hash)
                        first = mid + 1;
                else
                        last = mid;
        }
        return first;
}

/* Read an index leaf once per namespace transaction. */
static int
node_leaf(struct dir_edit *d, unsigned slot, struct dir_block **dbp)
{
        struct dir_node *nx = d->nx;
        const unsigned char *root = d->lx->leaf.data;
        const unsigned char *entry = root + DIR_DA_HEADER + 8 * slot;
        const uint32_t lbn = xfs_be32(entry + 4);
        struct dir_block *db;
        uint64_t fsb;
        uint32_t bound = 0;
        int error, count;

        for (unsigned i = 0; i < nx->nindex; i++)
                if (nx->lbn[i] == lbn) {
                        *dbp = &nx->index[i];
                        return 0;
                }
        if (nx->nindex == DIR_INDEX_SLOTS)
                return EOPNOTSUPP;
        db = &nx->index[nx->nindex];
        if ((error = dir_map(d, lbn, &fsb)) == 0)
                error = dir_read_block(d->dp->mount, fsb, XFS_BLFT_DIR_LEAFN, db);
        if (error != 0)
                return error == ENOENT ? EIO : error;
        count = xfs_dir_leaf_count(db->data, XFS_BLOCK_SIZE);
        if (xfs_be16(db->data + 8) != DIR_LEAFN_MAGIC || count <= 0 ||
            xfs_be32(db->data) != (slot + 1 < xfs_be16(root + 12) ?
            xfs_be32(entry + 12) : 0) ||
            xfs_be32(db->data + 4) != (slot != 0 ? xfs_be32(entry - 4) : 0))
                return EIO;
        (void)xfs_dir_leaf_entry(db->data, (unsigned)count - 1, &bound);
        if (bound != xfs_be32(entry) ||
            (slot != 0 && xfs_be32(db->data + DIR_DA_HEADER) < xfs_be32(entry - 8)))
                return EIO;
        nx->lbn[nx->nindex++] = lbn;
        *dbp = db;
        return 0;
}

/* Find name through one leaf, returning the data address and inode. */
static int
index_find(struct dir_edit *d, const unsigned char *leaf, uint32_t hash,
    const char *name, size_t len, struct dir_block **dbp, unsigned *at,
    uint32_t *address, uint64_t *ino)
{
        const unsigned count = xfs_be16(leaf + 12);
        uint32_t h = 0;

        for (unsigned i = 0; i < count; i++) {
                const unsigned char *e;
                uint32_t addr = xfs_dir_leaf_entry(leaf, i, &h);
                uint64_t offset;
                int error;

                if (h > hash)
                        break;
                if (h != hash || addr == 0)
                        continue;
                offset = (uint64_t)addr * 8;
                if (offset >= dir_size(d))
                        return EIO;
                error = dir_data(d, offset / XFS_BLOCK_SIZE, dbp);
                if (error != 0)
                        return error == ENOENT ? EIO : error;
                *at = (unsigned)(offset % XFS_BLOCK_SIZE);
                e = (*dbp)->data + *at;
                if (*at < 16 || *at > XFS_BLOCK_SIZE - 16 || xfs_be16(e) == 0xffff ||
                    11u + e[8] + d->dp->mount->ftype > XFS_BLOCK_SIZE - *at)
                        return EIO;
                if (e[8] == len && memcmp(e + 9, name, len) == 0) {
                        *address = addr;
                        *ino = xfs_be64(e);
                        return 0;
                }
        }
        return ENOENT;
}

/* Equal hashes may spill across adjacent leaves in the node tree. */
static int
leaf_find(struct dir_edit *d, const char *name, size_t len, struct dir_block **dbp,
    unsigned *at, uint32_t *address, uint64_t *ino, struct dir_block **leafp)
{
        const uint32_t hash = xfs_da_hash((const unsigned char *)name, len);
        struct dir_block *root = &d->lx->leaf;
        unsigned count, slot;
        int error;

        *leafp = root;
        if (root->type != XFS_BLFT_DA_NODE)
                return index_find(d, root->data, hash, name, len, dbp, at, address, ino);
        count = xfs_be16(root->data + 12);
        slot = node_slot(root->data, hash);
        for (; slot < count; slot++) {
                uint32_t bound = xfs_be32(root->data + DIR_DA_HEADER + 8 * slot);

                if (bound < hash)
                        break;
                if ((error = node_leaf(d, slot, leafp)) != 0)
                        return error;
                error = index_find(d, (*leafp)->data, hash, name, len, dbp, at, address, ino);
                if (error != ENOENT || bound > hash)
                        return error;
        }
        return ENOENT;
}

/* The longest free region in data block lbn, or zero for a hole. */
static unsigned
dir_best(const struct dir_edit *d, unsigned lbn)
{
        unsigned best;

        if (d->nx == NULL)
                best = xfs_dir_leaf_best(d->lx->leaf.data, XFS_BLOCK_SIZE, lbn);
        else
                best = xfs_be16(d->nx->free.data + 16 + 2 * lbn);
        return best == 0xffff ? 0 : best;
}

static void
dir_set_best(struct dir_edit *d, unsigned lbn, unsigned best)
{
        if (d->nx == NULL)
                xfs_dir_leaf_set_best(d->lx->leaf.data, XFS_BLOCK_SIZE, lbn, best);
        else
                store_be16(d->nx->free.data + 16 + 2 * lbn, (uint16_t)best);
}

/* The inode that name names in d, or ENOENT. */
static int
dir_lookup(struct dir_edit *d, const char *name, size_t len, uint64_t *ino)
{
        struct xfs_mount *xm = d->dp->mount;
        unsigned end, offset, at, bytes;
        int found, error;

        if (d->leaf) {
                struct dir_block *db, *leaf;
                uint32_t address;

                return leaf_find(d, name, len, &db, &at, &address, ino, &leaf);
        }
        if (!d->local)
                return xfs_dir_block_find(d->block.data, XFS_BLOCK_SIZE, xm->ftype, name,
                    (unsigned)len, &at, ino);
        error = short_dir_scan(dir_fork(d), (size_t)dir_size(d), xm->ftype, name, len, &found,
            &end, &offset);
        if (error == 0 && !found)
                error = ENOENT;
        if (error == 0)
                error = short_dir_find(dir_fork(d), xm->ftype, name, len, &at, &bytes, ino);
        return error;
}

/* Whether an entry for a name of len bytes fits d's short form. */
static int
dir_fits(struct dir_edit *d, size_t len)
{
        struct xfs_mount *xm = d->dp->mount;
        const unsigned char *fork = dir_fork(d);
        const unsigned width = fork[1] != 0 ? 8 : 4;
        unsigned end, offset;
        int found;

        if (!d->local)
                return 1;
        if (short_dir_scan(fork, (size_t)dir_size(d), xm->ftype, "", 0, &found, &end,
            &offset) != 0)
                return 0;
        return dir_size(d) + 3 + len + xm->ftype + width <= d->capacity && fork[0] < 255 &&
            offset + ((11 + len + xm->ftype + 7) & ~(size_t)7) <=
            ((size_t)XFS_BLOCK_SIZE << xm->dir_shift);
}

/*
 * Turn short-form directory d into a block-form directory, in one
 * transaction: a new block near the inode with the entries at the
 * offsets they had, and the inode's data fork as one extent. On success
 * d and the cached inode match the new form.
 */
static int
dir_convert(struct dir_edit *d, struct free_trans *t)
{
        struct xfs_inode *dp = d->dp;
        struct xfs_mount *xm = dp->mount;
        struct dir_block *db = &d->block;
        const uint64_t dino = d->ino;
        const unsigned fs_basic = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        const unsigned ishift = xm->ag_shift + xm->inop_shift;
        const uint32_t agmask = (uint32_t)((UINT64_C(1) << xm->ag_shift) - 1);
        unsigned char *fork = dir_fork(d);
        const uint64_t size = dir_size(d), nblocks = xfs_be64(d->disk + 64);
        size_t count = 0, payload;
        uint32_t ag = 0, agb = 0, got = 0;
        uint64_t bno;
        int error, bytes, fbytes;

        if (!d->local || xm->dir_shift != 0)
                return EOPNOTSUPP;
        if (xfs_be32(d->disk + 76) != 0)
                return EIO;
        error = xfs_dir_block_from_short(fork, (unsigned)size, xm->ftype, dino, db->data,
            XFS_BLOCK_SIZE);
        if (error != 0)
                return error;

        /* A block in the directory's group, near it, then any group. */
        error = ENOSPC;
        for (uint32_t i = 0; i < xm->agcount && error == ENOSPC; i++) {
                ag = (uint32_t)(((dino >> ishift) + i) % xm->agcount);
                if ((error = xfs_alloc_begin(&t->alloc, xm, ag)) == 0)
                        error = xfs_alloc_alloc(&t->alloc, i == 0 ?
                            (uint32_t)(dino >> xm->inop_shift) & agmask : 0, 1, 1, &agb, &got);
        }
        if (error != 0)
                return error;
        db->fsb = (uint64_t)ag << xm->ag_shift | agb;
        if ((error = xfs_fsblock(xm, db->fsb, 1, &bno)) != 0)
                return error;
        db->type = XFS_BLFT_DIR_BLOCK;
        db->daddr = bno * fs_basic;

        d->disk[5] = XFS_EXTENTS;
        dir_set_size(d, XFS_BLOCK_SIZE);
        store_be32(d->disk + 64, (uint32_t)((nblocks + 1) >> 32));
        store_be32(d->disk + 68, (uint32_t)(nblocks + 1));
        store_be32(d->disk + 76, 1);
        memset(fork, 0, d->capacity);
        encode_extent(fork, 0, db->fsb, 1, 0);

        bytes = xfs_log_encode_inode_extents(d->format, sizeof(d->format), dino, d->a.cluster,
            d->a.cluster_blocks, d->a.cluster_offset, 16);
        fbytes = xfs_log_encode_full_buffer(db->format, sizeof(db->format), db->daddr,
            fs_basic, XFS_BLFT_DIR_BLOCK);
        if (bytes < 0 || fbytes < 0)
                return EINVAL;
        xfs_log_swap_core(d->core, d->disk, d->dp->mount->native);
        t->vectors[count++] = (struct xfs_log_vector){ d->format, (size_t)bytes };
        t->vectors[count++] = (struct xfs_log_vector){ d->core, XFS_DINODE_CORE };
        t->vectors[count++] = (struct xfs_log_vector){ fork, 16 };
        t->vectors[count++] = (struct xfs_log_vector){ db->format, (size_t)fbytes };
        t->vectors[count++] = (struct xfs_log_vector){ db->data, XFS_BLOCK_SIZE };
        payload = XFS_LOG_CHECKPOINT_OVERHEAD + 5 * XFS_LOG_OP_SIZE + (size_t)bytes +
            XFS_DINODE_CORE + 16 + (size_t)fbytes + XFS_BLOCK_SIZE;
        if ((error = commit_alloc(xm, &t->alloc, t->vectors, count, payload, 0)) != 0)
                return error;
        /* The checkpoint is durable; a failure from here on needs recovery. */
        d->local = 0;
        dp->format = XFS_EXTENTS;
        dp->nextents = 1;
        memcpy(dp->fork, fork, dp->fork_size);
        dp->attr.va_size = XFS_BLOCK_SIZE;
        dp->attr.va_nblocks += XFS_BLOCK_SIZE / 512;
        memcpy(db->old, db->data, XFS_BLOCK_SIZE);
        error = write_home(xm, d->a.bno * fs_basic, XFS_BLOCK_SIZE, d->a.offset, d->disk,
            xm->inode_size);
        if (error == 0)
                error = xfs_write_block(xm, db->fsb, db->data);
        if (error == 0)
                error = xfs_alloc_write_home(&t->alloc);
        if (error == 0)
                error = blkdev_flush(xm->dev);
        if (error != 0)
                home_failed(xm, error);
        return error;
}

/* Allocate a run for directory d near near, or in another group. */
static int
dir_alloc_block(struct dir_edit *d, struct free_trans *t, uint64_t near, struct dir_block *db,
    unsigned type, unsigned length)
{
        struct xfs_mount *xm = d->dp->mount;
        const uint32_t agmask = (uint32_t)((UINT64_C(1) << xm->ag_shift) - 1);
        uint32_t ag = 0, agb = 0, got = 0;
        uint64_t bno;
        int error = ENOSPC;

        for (uint32_t i = 0; i < xm->agcount && error == ENOSPC; i++) {
                ag = (uint32_t)(((near >> xm->ag_shift) + i) % xm->agcount);
                if ((error = xfs_alloc_begin(&t->alloc, xm, ag)) == 0)
                        error = xfs_alloc_alloc(&t->alloc, i == 0 ? (uint32_t)near & agmask : 0,
                            length, length, &agb, &got);
        }
        if (error != 0)
                return error;
        db->fsb = (uint64_t)ag << xm->ag_shift | agb;
        if ((error = xfs_fsblock(xm, db->fsb, 1, &bno)) != 0)
                return error;
        db->daddr = bno * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        db->type = type;
        db->fresh = 0;
        return 0;
}

static int dir_commit_mappings(struct dir_edit *, struct free_trans *, uint64_t, uint32_t,
    unsigned);

/*
 * Turn block-form directory d into a leaf directory, in one transaction:
 * its block becomes the first data block, with the index's space unused,
 * and a new leaf block holds the index and the data block's best free
 * length.
 */
static int
dir_to_leaf(struct dir_edit *d, struct free_trans *t)
{
        struct xfs_mount *xm = d->dp->mount;
        struct dir_leaf *lx;
        int error;

        if (d->local || d->leaf || xfs_be32(d->disk + 76) != 1)
                return EIO;
        if (2 * 16 > d->capacity)
                return EOPNOTSUPP;
        if (d->lx == NULL)
                d->lx = kmem_alloc(sizeof(*d->lx), KM_SLEEP);
        lx = d->lx;
        lx->data[0] = d->block;
        lx->data[0].type = XFS_BLFT_DIR_DATA;
        lx->lbn[0] = 0;
        lx->ndata = 1;
        if ((error = xfs_dir_block_to_leaf(lx->data[0].data, XFS_BLOCK_SIZE, xm->ftype,
            lx->leaf.data)) != 0 ||
            (error = dir_alloc_block(d, t, d->block.fsb + 1, &lx->leaf,
            XFS_BLFT_DIR_LEAF1, 1)) != 0)
                return error;
        lx->leaf.fresh = 1;
        d->leaf = 1;
        return dir_commit_mappings(d, t, lx->leaf.fsb, DIR_LEAF_LBN, 1);
}

static int dir_log_blocks(struct dir_edit *, struct xfs_log_vector *, size_t *, size_t *);
static int dir_write_home(struct dir_edit *);

/* Commit the new mappings and all index/data edits for a shape change. */
static int
dir_commit_mappings(struct dir_edit *d, struct free_trans *t,
    uint64_t fsb, uint32_t lbn, unsigned nnew)
{
        struct xfs_inode *dp = d->dp;
        struct xfs_mount *xm = dp->mount;
        struct xfs_bmap *b = &t->bmap;
        size_t count = 0, payload = XFS_LOG_CHECKPOINT_OVERHEAD;
        unsigned fork_bytes, field;
        unsigned char *fork;
        uint64_t nblocks;
        int error, bytes, begun = 1;

        error = xfs_bmap_load(b, xm, d->disk, d->capacity);
        if (error == 0)
                error = xfs_bmap_map(b, lbn, fsb, nnew);
        if (error != 0)
                goto out;
        nblocks = xfs_be64(d->disk + 64) + nnew;
        store_be32(d->disk + 64, (uint32_t)(nblocks >> 32));
        store_be32(d->disk + 68, (uint32_t)nblocks);
        if ((error = xfs_bmap_plan(b, d->disk, &t->alloc, &begun, fsb)) != 0)
                goto out;

        field = d->disk[5] == XFS_BTREE ? XFS_ILOG_DBROOT : XFS_ILOG_DEXT;
        fork = field == XFS_ILOG_DBROOT ? b->root : dir_fork(d);
        fork_bytes = field == XFS_ILOG_DBROOT ? b->root_bytes : xfs_be32(d->disk + 76) * 16;
        bytes = xfs_log_encode_inode_fork(d->format, sizeof(d->format), d->ino,
            d->a.cluster, d->a.cluster_blocks, d->a.cluster_offset, field, fork_bytes);
        if (bytes < 0) {
                error = EINVAL;
                goto out;
        }
        xfs_log_swap_core(d->core, d->disk, d->dp->mount->native);
        t->vectors[count++] = (struct xfs_log_vector){ d->format, (size_t)bytes };
        t->vectors[count++] = (struct xfs_log_vector){ d->core, XFS_DINODE_CORE };
        t->vectors[count++] = (struct xfs_log_vector){ fork, fork_bytes };
        payload += 3 * XFS_LOG_OP_SIZE + (size_t)bytes + XFS_DINODE_CORE + fork_bytes;
        if ((error = dir_log_blocks(d, t->vectors, &count, &payload)) != 0 ||
            (error = xfs_bmap_log(b, t->vectors, &count, &payload)) != 0 ||
            (error = commit_alloc(xm, &t->alloc, t->vectors, count, payload, 0)) != 0)
                goto out;

        dp->format = d->disk[5];
        dp->nextents = xfs_be32(d->disk + 76);
        memcpy(dp->fork, dir_fork(d), dp->fork_size);
        dp->attr.va_size = (off_t)dir_size(d);
        dp->attr.va_nblocks = xfs_be64(d->disk + 64) * (XFS_BLOCK_SIZE / 512);
        error = dir_write_home(d);
        if (error == 0)
                error = xfs_bmap_write_home(b);
        if (error == 0)
                error = xfs_alloc_write_home(&t->alloc);
        if (error == 0)
                error = blkdev_flush(xm->dev);
        if (error != 0)
                home_failed(xm, error);
        else
                error = dir_open(d, dp);
out:
        xfs_bmap_release(b);
        return error;
}

/* Move the leaf's best-free table to the first block of free-index space. */
static int
dir_to_node(struct dir_edit *d, struct free_trans *t)
{
        struct dir_block *leaf = &d->lx->leaf, *fresh;
        unsigned char *free;
        const uint32_t ndata = (uint32_t)(dir_size(d) / XFS_BLOCK_SIZE);
        const uint32_t lbn = DIR_FREE_LBN;
        unsigned used = 0;
        int error;

        d->nx = kmem_alloc(sizeof(*d->nx), KM_SLEEP);
        d->nx->nindex = 0;
        fresh = &d->nx->free;
        if ((error = dir_alloc_block(d, t, leaf->fsb + 1, fresh, XFS_BLFT_DIR_FREE, 1)) != 0)
                return error;
        fresh->fresh = 1;
        free = fresh->data;
        memset(free, 0, XFS_BLOCK_SIZE);
        store_be32(free, DIR_FREE_MAGIC);
        store_be32(free + 8, ndata);
        for (unsigned i = 0; i < ndata; i++) {
                unsigned best = xfs_dir_leaf_best(leaf->data, XFS_BLOCK_SIZE, i);

                store_be16(free + 16 + 2 * i, (uint16_t)best);
                used += best != 0xffff;
        }
        store_be32(free + 12, used);
        memset(leaf->data + XFS_BLOCK_SIZE - 4 - 2 * ndata, 0, 4 + 2 * ndata);
        store_be16(leaf->data + 8, DIR_LEAFN_MAGIC);
        leaf->type = XFS_BLFT_DIR_LEAFN;
        return dir_commit_mappings(d, t, fresh->fsb, lbn, 1);
}

/* Give an indexed directory one more empty data block. */
static int
dir_grow(struct dir_edit *d, struct free_trans *t)
{
        struct dir_leaf *lx = d->lx;
        const uint32_t lbn = (uint32_t)(dir_size(d) / XFS_BLOCK_SIZE);
        struct dir_block *db;
        uint64_t near;
        int error;

        if (lx->ndata == DIR_DATA_SLOTS || lbn >= DIR_LEAF_LBN ||
            (d->nx != NULL && lbn >= DIR_FREE_CAP))
                return EOPNOTSUPP;
        if ((error = dir_map(d, lbn - 1, &near)) != 0)
                return error == ENOENT ? EIO : error;
        db = &lx->data[lx->ndata];
        if ((error = dir_alloc_block(d, t, near + 1, db, XFS_BLFT_DIR_DATA, 1)) != 0)
                return error;
        db->fresh = 1;
        xfs_dir_data_init(db->data, XFS_BLOCK_SIZE);
        lx->lbn[lx->ndata++] = lbn;
        if (d->nx != NULL) {
                unsigned char *free = d->nx->free.data;

                dir_set_best(d, lbn, xfs_dir_data_best(db->data));
                store_be32(free + 8, lbn + 1);
                store_be32(free + 12, xfs_be32(free + 12) + 1);
        } else {
                error = xfs_dir_leaf_add_best(lx->leaf.data, XFS_BLOCK_SIZE,
                    xfs_dir_data_best(db->data));
                if (error != 0)
                        return error;
        }
        dir_set_size(d, dir_size(d) + XFS_BLOCK_SIZE);
        return dir_commit_mappings(d, t, db->fsb, lbn, 1);
}

/* Find one unused logical block in index space, at or after start. */
static int
dir_index_hole(struct dir_edit *d, uint32_t *lbn)
{
        while (*lbn < DIR_FREE_LBN) {
                struct xfs_extent ex;
                int error = xfs_find_extent(d->dp, *lbn, &ex);

                if (error != 0)
                        return error;
                if (ex.count == 0 || *lbn < ex.start)
                        return 0;
                if (ex.start + ex.count > DIR_FREE_LBN)
                        return EIO;
                *lbn = (uint32_t)(ex.start + ex.count);
        }
        return EOPNOTSUPP;
}

/* Split a full LEAFN, keeping the root and sibling links consistent. */
static int
dir_split_leaf(struct dir_edit *d, struct free_trans *t, unsigned slot, struct dir_block *leaf)
{
        struct dir_node *nx = d->nx;
        struct dir_block *root = &d->lx->leaf, *left = leaf, *right, *after = NULL;
        struct dir_block *fresh;
        uint32_t lbn = DIR_LEAF_LBN + 1;
        unsigned char *entry = root->data + DIR_DA_HEADER + slot * 8;
        const int standalone = root == leaf;
        const unsigned count = standalone ? 0 : xfs_be16(root->data + 12);
        const unsigned half = DIR_DA_CAP / 2;
        const uint32_t next = xfs_be32(leaf->data);
        uint32_t left_lbn, right_lbn;
        int error;

        if (count == DIR_DA_CAP)
                return EOPNOTSUPP;
        if (next != 0 && (error = node_leaf(d, slot + 1, &after)) != 0)
                return error;
        if (nx->nindex + (standalone ? 2 : 1) > DIR_INDEX_SLOTS)
                return EOPNOTSUPP;
        if ((error = dir_index_hole(d, &lbn)) != 0)
                return error;
        if (standalone) {
                uint32_t second = lbn + 1;

                if ((error = dir_index_hole(d, &second)) != 0)
                        return error;
                if (second != lbn + 1)
                        return EOPNOTSUPP;
        }
        fresh = &nx->index[nx->nindex];
        if ((error = dir_alloc_block(d, t, leaf->fsb + 1, fresh, XFS_BLFT_DIR_LEAFN,
            standalone ? 2 : 1)) != 0)
                return error;
        fresh->fresh = 1;
        nx->lbn[nx->nindex++] = lbn;
        right = fresh;
        right_lbn = lbn;
        if (standalone) {
                left = fresh;
                memcpy(left->data, leaf->data, XFS_BLOCK_SIZE);
                right = &nx->index[nx->nindex];
                right->fsb = left->fsb + 1;
                right->daddr = left->daddr + XFS_BLOCK_SIZE / XFS_LOG_BASIC;
                right->type = XFS_BLFT_DIR_LEAFN;
                right->fresh = 1;
                left_lbn = lbn;
                right_lbn = lbn + 1;
                nx->lbn[nx->nindex++] = right_lbn;
        } else {
                left_lbn = xfs_be32(entry + 4);
        }
        memset(right->data, 0, XFS_BLOCK_SIZE);
        memcpy(right->data + DIR_DA_HEADER, left->data + DIR_DA_HEADER + half * 8,
            (DIR_DA_CAP - half) * 8);
        memset(left->data + DIR_DA_HEADER + half * 8, 0, (DIR_DA_CAP - half) * 8);
        store_be16(left->data + 12, half);
        store_be32(left->data, right_lbn);
        store_be32(right->data, next);
        store_be32(right->data + 4, left_lbn);
        store_be16(right->data + 8, DIR_LEAFN_MAGIC);
        store_be16(right->data + 12, DIR_DA_CAP - half);
        if (after != NULL)
                store_be32(after->data + 4, right_lbn);

        if (standalone) {
                memset(root->data, 0, XFS_BLOCK_SIZE);
                root->type = XFS_BLFT_DA_NODE;
                store_be16(root->data + 8, DIR_NODE_MAGIC);
                store_be16(root->data + 14, 1);
        } else {
                memmove(entry + 16, entry + 8, (count - slot - 1) * 8);
        }
        store_be16(root->data + 12, standalone ? 2 : count + 1);
        store_be32(entry, xfs_be32(left->data + DIR_DA_HEADER + (half - 1) * 8));
        store_be32(entry + 4, left_lbn);
        store_be32(entry + 8, xfs_be32(right->data + DIR_DA_HEADER + (DIR_DA_CAP - half - 1) * 8));
        store_be32(entry + 12, right_lbn);
        return dir_commit_mappings(d, t, fresh->fsb, lbn, standalone ? 2 : 1);
}

/*
 * Make room in d for name, before any other change to it: a short-form
 * directory that it would outgrow becomes a block; a block without room
 * becomes a leaf directory; a full leaf grows into node form. An
 * indexed directory whose data blocks have no room gains one.
 */
static int
dir_make_room(struct dir_edit *d, struct free_trans *t, const char *name, size_t len)
{
        struct xfs_mount *xm = d->dp->mount;
        const unsigned need = (unsigned)(11 + len + xm->ftype + 7) & ~7u;
        unsigned at, i, ndata;
        int error;

        if (d->local) {
                if (dir_fits(d, len))
                        return 0;
                if ((error = dir_convert(d, t)) != 0)
                        return error;
        }
        if (!d->leaf) {
                /* Try the add, then put the block back as it was. */
                error = xfs_dir_block_add(d->block.data, XFS_BLOCK_SIZE, xm->ftype, name,
                    (unsigned)len, 0, 0, &at);
                memcpy(d->block.data, d->block.old, XFS_BLOCK_SIZE);
                if (error != ENOSPC)
                        return error;
                if ((error = dir_to_leaf(d, t)) != 0)
                        return error;
        }
        ndata = (unsigned)(dir_size(d) / XFS_BLOCK_SIZE);
        for (i = 0; i < ndata && dir_best(d, i) < need; i++)
                ;
        if (d->nx == NULL) {
                error = xfs_dir_leaf_room(d->lx->leaf.data, XFS_BLOCK_SIZE, i < ndata ? 0 : 1);
                if (error == 0)
                        return i < ndata ? 0 : dir_grow(d, t);
                if (error != ENOSPC || (error = dir_to_node(d, t)) != 0)
                        return error;
        }

        struct dir_block *leaf = &d->lx->leaf;
        unsigned slot = 0;

        if (leaf->type == XFS_BLFT_DA_NODE) {
                slot = node_slot(leaf->data, xfs_da_hash((const unsigned char *)name, len));
                if ((error = node_leaf(d, slot, &leaf)) != 0)
                        return error;
        }
        error = xfs_dir_leaf_room(leaf->data, XFS_BLOCK_SIZE, 0);
        if (error == ENOSPC)
                error = dir_split_leaf(d, t, slot, leaf);
        if (error != 0)
                return error;
        return i < ndata ? 0 : dir_grow(d, t);
}

/* Add name to an indexed directory, in a data block with room for it. */
static int
leaf_add(struct dir_edit *d, const char *name, size_t len, uint64_t ino, unsigned type)
{
        struct xfs_mount *xm = d->dp->mount;
        const unsigned need = (unsigned)(11 + len + xm->ftype + 7) & ~7u;
        const unsigned ndata = (unsigned)(dir_size(d) / XFS_BLOCK_SIZE);
        const uint32_t hash = xfs_da_hash((const unsigned char *)name, len);
        struct dir_block *db, *leaf, *root = &d->lx->leaf;
        unsigned i, at, slot = 0;
        uint32_t address, bound = 0;
        uint64_t old;
        int error = leaf_find(d, name, len, &db, &at, &address, &old, &leaf);

        if (error != ENOENT)
                return error == 0 ? EEXIST : error;
        leaf = root;
        if (root->type == XFS_BLFT_DA_NODE) {
                slot = node_slot(root->data, hash);
                if ((error = node_leaf(d, slot, &leaf)) != 0)
                        return error;
        }
        for (i = 0; i < ndata && dir_best(d, i) < need; i++)
                ;
        if (i == ndata)
                return EIO;             /* the caller made room */
        if ((error = dir_data(d, i, &db)) != 0 ||
            (error = xfs_dir_data_add(db->data, XFS_BLOCK_SIZE, xm->ftype, name,
            (unsigned)len, ino, type, &at)) != 0)
                return error == ENOSPC ? EIO : error;
        dir_set_best(d, i, xfs_dir_data_best(db->data));
        error = xfs_dir_leaf_add(leaf->data, XFS_BLOCK_SIZE, hash,
            (uint32_t)(((uint64_t)i * XFS_BLOCK_SIZE + at) / 8));
        if (error == 0 && root->type == XFS_BLFT_DA_NODE) {
                (void)xfs_dir_leaf_entry(leaf->data, xfs_be16(leaf->data + 12) - 1, &bound);
                store_be32(root->data + DIR_DA_HEADER + 8 * slot, bound);
        }
        return error == ENOSPC ? EIO : error;
}

/* Remove name from an indexed directory, returning its inode. */
static int
leaf_remove(struct dir_edit *d, const char *name, size_t len, uint64_t *ino)
{
        struct xfs_mount *xm = d->dp->mount;
        struct dir_block *db, *leaf;
        unsigned at;
        uint32_t address;
        int error = leaf_find(d, name, len, &db, &at, &address, ino, &leaf);

        if (error != 0)
                return error;
        if ((error = xfs_dir_data_remove(db->data, XFS_BLOCK_SIZE, xm->ftype, at)) != 0 ||
            (error = xfs_dir_leaf_remove(leaf->data, XFS_BLOCK_SIZE,
            xfs_da_hash((const unsigned char *)name, len), address)) != 0)
                return error;
        dir_set_best(d, (unsigned)((uint64_t)address * 8 / XFS_BLOCK_SIZE),
            xfs_dir_data_best(db->data));
        return 0;
}

/*
 * Add name for inode ino of entry type type. The caller made room.
 */
static int
dir_add(struct dir_edit *d, const char *name, size_t len, uint64_t ino, unsigned type)
{
        struct xfs_mount *xm = d->dp->mount;
        unsigned char *fork = dir_fork(d), *e;
        unsigned end, offset, width, bytes, at;
        int found, error;

        if (d->leaf)
                return leaf_add(d, name, len, ino, type);
        if (!d->local) {
                error = xfs_dir_block_add(d->block.data, XFS_BLOCK_SIZE, xm->ftype, name,
                    (unsigned)len, ino, type, &at);
                return error == ENOSPC ? EOPNOTSUPP : error;
        }
        if (!dir_fits(d, len))
                return EIO;
        if ((error = short_dir_scan(fork, (size_t)dir_size(d), xm->ftype, name, len, &found,
            &end, &offset)) != 0)
                return error;
        if (found)
                return EEXIST;
        width = fork[1] != 0 ? 8 : 4;
        if (width == 4 && ino > UINT32_MAX)
                return EOPNOTSUPP;
        bytes = 3 + (unsigned)len + xm->ftype + width;
        /* The entry goes last, past the highest offset in use. */
        e = fork + end;
        e[0] = (unsigned char)len;
        store_be16(e + 1, (uint16_t)offset);
        memcpy(e + 3, name, len);
        if (xm->ftype)
                e[3 + len] = (unsigned char)type;
        if (width == 8)
                store_be32(e + bytes - 8, (uint32_t)(ino >> 32));
        store_be32(e + bytes - 4, (uint32_t)ino);
        fork[0]++;
        dir_set_size(d, dir_size(d) + bytes);
        return 0;
}

/* Remove name from d, returning the inode it named. */
static int
dir_remove(struct dir_edit *d, const char *name, size_t len, uint64_t *ino)
{
        struct xfs_mount *xm = d->dp->mount;
        unsigned char *fork = dir_fork(d);
        const uint64_t size = dir_size(d);
        unsigned at, bytes;
        int error;

        if (d->leaf)
                return leaf_remove(d, name, len, ino);
        if (!d->local)
                return xfs_dir_block_remove(d->block.data, XFS_BLOCK_SIZE, xm->ftype, name,
                    (unsigned)len, ino);
        if ((error = dir_lookup(d, name, len, ino)) != 0 ||
            (error = short_dir_find(fork, xm->ftype, name, len, &at, &bytes, ino)) != 0)
                return error;
        if (fork[1] != 0)
                return EOPNOTSUPP;
        /* Close the gap; the other entries keep their offsets. */
        memmove(fork + at, fork + at + bytes, (size_t)size - at - bytes);
        memset(fork + size - bytes, 0, bytes);
        fork[0]--;
        dir_set_size(d, size - bytes);
        return 0;
}

/* Point name's entry in d at inode ino of entry type type instead. */
static int
dir_replace(struct dir_edit *d, const char *name, size_t len, uint64_t ino, unsigned type)
{
        struct xfs_mount *xm = d->dp->mount;
        unsigned char *e;
        unsigned at, bytes;
        uint64_t old;
        int error;

        if (d->leaf) {
                struct dir_block *db, *leaf;
                uint32_t address;

                if ((error = leaf_find(d, name, len, &db, &at, &address, &old, &leaf)) != 0)
                        return error;
                e = db->data + at;
                store_be32(e, (uint32_t)(ino >> 32));
                store_be32(e + 4, (uint32_t)ino);
                if (xm->ftype)
                        e[9 + len] = (unsigned char)type;
                return 0;
        }
        if (!d->local) {
                if ((error = xfs_dir_block_find(d->block.data, XFS_BLOCK_SIZE, xm->ftype, name,
                    (unsigned)len, &at, &old)) != 0)
                        return error;
                e = d->block.data + at;
                store_be32(e, (uint32_t)(ino >> 32));
                store_be32(e + 4, (uint32_t)ino);
                if (xm->ftype)
                        e[9 + len] = (unsigned char)type;
                return 0;
        }
        if ((error = dir_lookup(d, name, len, &old)) != 0 ||
            (error = short_dir_find(dir_fork(d), xm->ftype, name, len, &at, &bytes,
            &old)) != 0)
                return error;
        e = dir_fork(d) + at;
        if (dir_fork(d)[1] == 0 && ino > UINT32_MAX)
                return EOPNOTSUPP;
        if (xm->ftype)
                e[3 + len] = (unsigned char)type;
        if (dir_fork(d)[1] != 0)
                store_be32(e + bytes - 8, (uint32_t)(ino >> 32));
        store_be32(e + bytes - 4, (uint32_t)ino);
        return 0;
}

/* d's parent, from its short-form header or its ".." entry. */
static int
dir_parent(struct dir_edit *d, uint64_t *parent)
{
        const unsigned char *fork = dir_fork(d);

        if (!d->local)
                return dir_lookup(d, "..", 2, parent);
        *parent = fork[1] != 0 ? xfs_be64(fork + 2) : xfs_be32(fork + 2);
        return 0;
}

static int
dir_set_parent(struct dir_edit *d, uint64_t parent)
{
        unsigned char *fork = dir_fork(d);

        if (!d->local)
                return dir_replace(d, "..", 2, parent, FT_DIR);
        if (fork[1] != 0) {
                store_be32(fork + 2, (uint32_t)(parent >> 32));
                store_be32(fork + 6, (uint32_t)parent);
        } else if (parent > UINT32_MAX) {
                return EOPNOTSUPP;
        } else {
                store_be32(fork + 2, (uint32_t)parent);
        }
        return 0;
}

/* Whether leaf directory d's blocks name only "." and "..". */
static int
leaf_is_empty(struct dir_edit *d)
{
        struct xfs_mount *xm = d->dp->mount;
        const uint64_t ndata = dir_size(d) / XFS_BLOCK_SIZE;
        struct xfs_empty_dir ed = { .self = d->ino };
        unsigned char *p = kmem_alloc(XFS_BLOCK_SIZE, KM_SLEEP);
        int error = 0;

        for (uint64_t lbn = 0; lbn < ndata && error == 0; lbn++) {
                uint64_t fsb;

                error = dir_map(d, lbn, &fsb);
                if (error == ENOENT && d->nx != NULL &&
                    xfs_be16(d->nx->free.data + 16 + 2 * lbn) == 0xffff) {
                        error = 0;
                        continue;
                }
                if (error == 0 && (error = xfs_read_block(xm, fsb, p)) == 0)
                        error = xfs_empty_dir_block(p, XFS_BLOCK_SIZE, lbn * XFS_BLOCK_SIZE,
                            xm->ftype, &ed);
        }
        if (error == 0)
                error = xfs_empty_dir_block(d->lx->leaf.data, XFS_BLOCK_SIZE, XFS_DIR_SPACE,
                    xm->ftype, &ed);
        if (error == 0 && d->lx->leaf.type == XFS_BLFT_DA_NODE) {
                const unsigned char *root = d->lx->leaf.data;
                unsigned count = xfs_be16(root + 12);

                for (unsigned i = 0; i < count && error == 0; i++) {
                        uint64_t lbn = xfs_be32(root + DIR_DA_HEADER + i * 8 + 4), fsb;

                        if ((error = dir_map(d, lbn, &fsb)) == 0 &&
                            (error = xfs_read_block(xm, fsb, p)) == 0)
                                error = xfs_empty_dir_block(p, XFS_BLOCK_SIZE,
                                    lbn * XFS_BLOCK_SIZE, xm->ftype, &ed);
                }
        }
        if (error == 0)
                error = xfs_empty_dir_done(&ed);
        kmem_free(p, XFS_BLOCK_SIZE);
        return error == 0;
}

/* Whether d holds no names but "." and "..". */
static int
dir_is_empty(struct dir_edit *d)
{
        uint64_t parent;

        if (d->local)
                return dir_fork(d)[0] == 0;
        if (d->leaf)
                return leaf_is_empty(d);
        return xfs_empty_block_dir(d->block.data, XFS_BLOCK_SIZE, d->dp->mount->ftype,
            d->ino, &parent) == 0;
}

static void
dir_touch(struct dir_edit *d, const struct timespec *now, int links)
{
        store_be32(d->disk + 16, xfs_be32(d->disk + 16) + (uint32_t)links);
        store_time(d->dp->mount, d->disk + 40, now);
        store_time(d->dp->mount, d->disk + 48, now);
}

/* Log the changed directory buffers, including a node's free index. */
static int
dir_log_blocks(struct dir_edit *d, struct xfs_log_vector *v, size_t *count, size_t *payload)
{
        int error;

        if (!d->leaf)
                return log_dir_block(&d->block, v, count, payload);
        for (unsigned i = 0; i < d->lx->ndata; i++)
                if ((error = log_dir_block(&d->lx->data[i], v, count, payload)) != 0)
                        return error;
        error = log_dir_block(&d->lx->leaf, v, count, payload);
        if (error != 0 || d->nx == NULL)
                return error;
        for (unsigned i = 0; i < d->nx->nindex; i++)
                if ((error = log_dir_block(&d->nx->index[i], v, count, payload)) != 0)
                        return error;
        return log_dir_block(&d->nx->free, v, count, payload);
}

/* Log d: its core, and its local data or the chunks of its block that changed. */
static int
dir_log(struct dir_edit *d, struct xfs_log_vector *v, size_t *count, size_t *payload)
{
        const unsigned dbytes = (unsigned)dir_size(d), padded = (dbytes + 3) & ~3u;
        int bytes;

        if (d->local) {
                /* The region is padded to four bytes; the format gives the exact size. */
                memset(dir_fork(d) + dbytes, 0, padded - dbytes);
                bytes = xfs_log_encode_inode_fork(d->format, sizeof(d->format), d->ino,
                    d->a.cluster, d->a.cluster_blocks, d->a.cluster_offset, XFS_ILOG_DDATA,
                    dbytes);
        } else {
                bytes = xfs_log_encode_inode(d->format, sizeof(d->format), d->ino,
                    d->a.cluster, d->a.cluster_blocks, d->a.cluster_offset);
        }
        if (bytes < 0)
                return EINVAL;
        xfs_log_swap_core(d->core, d->disk, d->dp->mount->native);
        v[(*count)++] = (struct xfs_log_vector){ d->format, XFS_LOG_INODE_FORMAT };
        v[(*count)++] = (struct xfs_log_vector){ d->core, XFS_DINODE_CORE };
        *payload += 2 * XFS_LOG_OP_SIZE + XFS_LOG_INODE_FORMAT + XFS_DINODE_CORE;
        if (d->local) {
                v[(*count)++] = (struct xfs_log_vector){ dir_fork(d), padded };
                *payload += XFS_LOG_OP_SIZE + padded;
                return 0;
        }
        return dir_log_blocks(d, v, count, payload);
}

static int
dir_block_home(struct xfs_mount *xm, struct dir_block *db)
{
        if (!db->fresh && memcmp(db->old, db->data, XFS_BLOCK_SIZE) == 0)
                return 0;
        return xfs_write_block(xm, db->fsb, db->data);
}

static int
dir_write_home(struct dir_edit *d)
{
        struct xfs_mount *xm = d->dp->mount;
        int error = write_home(xm, d->a.bno * (XFS_BLOCK_SIZE / XFS_LOG_BASIC), XFS_BLOCK_SIZE,
            d->a.offset, d->disk, xm->inode_size);

        if (error != 0 || d->local)
                return error;
        if (!d->leaf)
                return dir_block_home(xm, &d->block);
        for (unsigned i = 0; i < d->lx->ndata && error == 0; i++)
                error = dir_block_home(xm, &d->lx->data[i]);
        if (error == 0)
                error = dir_block_home(xm, &d->lx->leaf);
        if (error == 0 && d->nx != NULL) {
                for (unsigned i = 0; i < d->nx->nindex && error == 0; i++)
                        error = dir_block_home(xm, &d->nx->index[i]);
                if (error == 0)
                        error = dir_block_home(xm, &d->nx->free);
        }
        return error;
}

/* The cached inode after d's transaction is durable. */
static void
dir_cache(struct dir_edit *d)
{
        struct xfs_inode *dp = d->dp;

        memcpy(dp->fork, dir_fork(d), dp->fork_size);
        dp->attr.va_size = (off_t)dir_size(d);
        dp->attr.va_nlink = xfs_be32(d->disk + 16);
        (void)xfs_inode_time(dp->mount, d->disk + 40, &dp->attr.va_mtime);
        (void)xfs_inode_time(dp->mount, d->disk + 48, &dp->attr.va_ctime);
}

/* Read inode ino into e and check that it is live. */
static int
inode_open(struct inode_edit *e, struct xfs_mount *xm, uint64_t ino)
{
        int error;

        e->ino = ino;
        e->linked = 0;
        e->ddata = 0;
        if ((error = xfs_inode_home(xm, ino, &e->a)) != 0 ||
            (error = read_home_inode(xm, &e->a, e->disk)) != 0)
                return error;
        if (xfs_be16(e->disk) != XFS_INODE_MAGIC || e->disk[4] != 2 ||
            xfs_be16(e->disk + 2) == 0 || xfs_be32(e->disk + 16) == 0)
                return EIO;
        return 0;
}

/*
 * Put e, which has lost its last link, at the head of its group's AGI
 * unlinked bucket in transaction t. The transaction's AGI is e's group's.
 */
static int
inode_unlink(struct inode_edit *e, struct free_trans *t, struct xfs_mount *xm)
{
        const unsigned ishift = xm->ag_shift + xm->inop_shift;
        const uint32_t agino = (uint32_t)(e->ino & ((UINT64_C(1) << ishift) - 1));
        uint32_t head;
        int error;

        if (xfs_be32(e->disk + DI_NEXT) != NULL_AGINO)
                return EIO;
        if ((error = xfs_alloc_begin(&t->alloc, xm, (uint32_t)(e->ino >> ishift))) != 0 ||
            (error = xfs_ialloc_begin(&t->alloc)) != 0)
                return error;
        head = xfs_iunlink_head(&t->alloc, agino);
        if (head == agino)
                return EIO;
        store_be32(e->disk + DI_NEXT, head);
        xfs_iunlink_set_head(&t->alloc, agino, agino);
        e->linked = 1;
        return 0;
}

static int
inode_log(const struct xfs_mount *xm, struct inode_edit *e, struct xfs_log_vector *v,
    size_t *count, size_t *payload)
{
        const unsigned padded = (e->ddata + 3) & ~3u;
        const unsigned field = e->disk[5] == XFS_LOCAL ? XFS_ILOG_DDATA : XFS_ILOG_DEXT;
        int bytes = e->ddata != 0 ?
            xfs_log_encode_inode_fork(e->format, sizeof(e->format), e->ino, e->a.cluster,
            e->a.cluster_blocks, e->a.cluster_offset, field, e->ddata) :
            xfs_log_encode_inode(e->format, sizeof(e->format), e->ino, e->a.cluster,
            e->a.cluster_blocks, e->a.cluster_offset);

        if (bytes < 0)
                return EINVAL;
        xfs_log_swap_core(e->core, e->disk, xm->native);
        v[(*count)++] = (struct xfs_log_vector){ e->format, XFS_LOG_INODE_FORMAT };
        v[(*count)++] = (struct xfs_log_vector){ e->core, XFS_DINODE_CORE };
        *payload += 2 * XFS_LOG_OP_SIZE + XFS_LOG_INODE_FORMAT + XFS_DINODE_CORE;
        if (e->ddata != 0) {
                v[(*count)++] = (struct xfs_log_vector){ e->disk + XFS_INODE_CORE, padded };
                *payload += XFS_LOG_OP_SIZE + padded;
        }
        return e->linked ? log_link(&e->link, &e->a, e->disk, v, count, payload) : 0;
}

static int
inode_write_home(struct inode_edit *e, struct xfs_mount *xm)
{
        return write_home(xm, e->a.bno * (XFS_BLOCK_SIZE / XFS_LOG_BASIC), XFS_BLOCK_SIZE,
            e->a.offset, e->disk, xm->inode_size);
}

/*
 * Commit the directories and inodes as one transaction, with t's AGI and
 * free-space changes when alloc is set, and write them home. *durable is
 * set once the checkpoint is in the journal.
 */
static int
commit_names(struct xfs_mount *xm, struct free_trans *t, struct dir_edit **dirs,
    unsigned ndirs, struct inode_edit **inodes, unsigned ninodes, int alloc, int *durable)
{
        size_t count = 0, payload = XFS_LOG_CHECKPOINT_OVERHEAD;
        int error = 0;

        *durable = 0;
        for (unsigned i = 0; i < ndirs && error == 0; i++)
                error = dir_log(dirs[i], t->vectors, &count, &payload);
        for (unsigned i = 0; i < ninodes && error == 0; i++)
                error = inode_log(xm, inodes[i], t->vectors, &count, &payload);
        if (error != 0)
                return error;
        if (alloc)
                error = commit_alloc(xm, &t->alloc, t->vectors, count, payload, 0);
        else if (payload > xm->log->record_size)
                error = EOPNOTSUPP;
        else
                error = xfs_log_commit(xm, t->vectors, count, 0);
        if (error != 0)
                return error;
        /* The checkpoint is durable; a failure from here on needs recovery. */
        *durable = 1;
        for (unsigned i = 0; i < ndirs && error == 0; i++)
                error = dir_write_home(dirs[i]);
        for (unsigned i = 0; i < ninodes && error == 0; i++)
                error = inode_write_home(inodes[i], xm);
        if (error == 0 && alloc)
                error = xfs_alloc_write_home(&t->alloc);
        if (error == 0)
                error = blkdev_flush(xm->dev);
        if (error != 0)
                home_failed(xm, error);
        return error;
}

/* Take the rwlocks of up to four directories for update, in inode order. */
static void
lock_dirs(struct xfs_inode **dirs, unsigned n)
{
        for (unsigned i = 1; i < n; i++) {
                struct xfs_inode *ip = dirs[i];
                unsigned j = i;

                while (j > 0 && (dirs[j - 1] == NULL || (ip != NULL &&
                    dirs[j - 1]->attr.va_nodeid > ip->attr.va_nodeid))) {
                        dirs[j] = dirs[j - 1];
                        j--;
                }
                dirs[j] = ip;
        }
        for (unsigned i = 0; i < n; i++)
                if (dirs[i] != NULL && (i == 0 || dirs[i] != dirs[i - 1]))
                        mrupdate(&dirs[i]->rwlock);
}

static void
unlock_dirs(struct xfs_inode *const *dirs, unsigned n)
{
        for (unsigned i = n; i-- > 0;)
                if (dirs[i] != NULL && (i == 0 || dirs[i] != dirs[i - 1]))
                        mrunlock(&dirs[i]->rwlock);
}

/*
 * Give the volume a new chunk of 64 free inodes, in a transaction of its
 * own, for a directory dino that found none: blocks at the inode
 * alignment, in dino's group near it, else in the others near their
 * newest chunk, low enough that the inode numbers fit 32 bits; a record
 * in the inode B+tree; and the chunk's inode blocks, each inode free
 * (only its magic, version, generation and an empty unlinked pointer),
 * logged whole. ENOSPC when no group has room or the inode share of the
 * volume (imax_pct) is used up; EOPNOTSUPP when the chunk would not fit
 * one log record, including any inode-tree splits.
 */
static int
new_chunk(struct xfs_mount *xm, struct free_trans *t, uint64_t dino)
{
        const unsigned ishift = xm->ag_shift + xm->inop_shift;
        const unsigned fs_basic = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        const uint32_t blocks = 64u >> xm->inop_shift;
        const size_t fsize = XFS_BUF_FORMAT_BYTES(XFS_BLOCK_SIZE);
        uint32_t ag = 0, agb = 0, align;
        unsigned char *data, *formats;
        size_t count = 0, payload = XFS_LOG_CHECKPOINT_OVERHEAD;
        struct timespec now;
        uint64_t icount, max;
        int error = ENOSPC;

        if (!xm->inode_align || blocks == 0 ||
            64u * xm->inode_size + XFS_BLOCK_SIZE > xm->log->record_size ||
            2 * blocks + 3 + (XFS_ALLOC_BLOCKS + 4 + XFS_IALLOC_BLOCKS) * 17 > FREE_VECTORS)
                return EOPNOTSUPP;
        for (uint32_t i = 0; i < xm->agcount && error == ENOSPC; i++) {
                uint64_t first, limit;
                uint32_t near;

                ag = (uint32_t)(((dino >> ishift) + i) % xm->agcount);
                first = (uint64_t)ag << ishift;
                if (first > UINT32_MAX)
                        continue;
                if ((error = xfs_alloc_begin(&t->alloc, xm, ag)) != 0 ||
                    (error = xfs_ialloc_begin(&t->alloc)) != 0)
                        return error;
                /* The share of the volume that inodes may take. */
                icount = xfs_be64(t->alloc.sb.data + 128);
                max = xm->blocks * t->alloc.sb.data[127] / 100;
                if (t->alloc.sb.data[127] != 0 &&
                    ((icount + 64) >> xm->inop_shift) > max)
                        return ENOSPC;
                align = xfs_be32(t->alloc.sb.data + 180);
                if (align == 0)
                        align = 1;
                if (i == 0)
                        near = (uint32_t)((dino & ((UINT64_C(1) << ishift) - 1)) >>
                            xm->inop_shift);
                else if ((near = xfs_be32(t->alloc.agi.data + 32)) != UINT32_MAX)
                        near >>= xm->inop_shift;
                else
                        near = 0;
                limit = ((UINT64_C(1) << 32) - first) >> xm->inop_shift;
                error = xfs_alloc_aligned(&t->alloc, near, blocks, align,
                    limit < t->alloc.length ? (uint32_t)limit : t->alloc.length, &agb);
                if (error == 0)
                        error = xfs_ialloc_add(&t->alloc, agb << xm->inop_shift);
        }
        if (error != 0)
                return error;

        data = kmem_zalloc((size_t)blocks * XFS_BLOCK_SIZE, KM_SLEEP);
        formats = kmem_alloc((size_t)blocks * fsize, KM_SLEEP);
        gethrestime(&now);
        for (unsigned i = 0; i < 64; i++) {
                unsigned char *disk = data + (size_t)i * xm->inode_size;

                store_be16(disk, XFS_INODE_MAGIC);
                disk[4] = 2;
                store_be32(disk + 92, (uint32_t)now.tv_nsec * 2654435761u + i);
                store_be32(disk + XFS_DINODE_CORE, UINT32_MAX);
        }
        for (uint32_t i = 0; i < blocks; i++) {
                uint64_t bno;
                int bytes;

                if ((error = xfs_fsblock(xm, ((uint64_t)ag << xm->ag_shift) | (agb + i), 1,
                    &bno)) != 0)
                        goto out;
                bytes = xfs_log_encode_full_buffer(formats + i * fsize, fsize,
                    bno * fs_basic, fs_basic, XFS_BLFT_DINO);
                if (bytes < 0) {
                        error = EINVAL;
                        goto out;
                }
                t->vectors[count++] = (struct xfs_log_vector){ formats + i * fsize,
                        (size_t)bytes };
                t->vectors[count++] = (struct xfs_log_vector){ data +
                        (size_t)i * XFS_BLOCK_SIZE, XFS_BLOCK_SIZE };
                payload += 2 * XFS_LOG_OP_SIZE + (size_t)bytes + XFS_BLOCK_SIZE;
        }
        if ((error = commit_alloc(xm, &t->alloc, t->vectors, count, payload, 0)) != 0)
                goto out;
        /* The checkpoint is durable; a failure from here on needs recovery. */
        for (uint32_t i = 0; i < blocks && error == 0; i++) {
                uint64_t bno;

                if ((error = xfs_fsblock(xm, ((uint64_t)ag << xm->ag_shift) | (agb + i), 1,
                    &bno)) == 0)
                        error = write_home(xm, bno * fs_basic, XFS_BLOCK_SIZE, 0,
                            data + (size_t)i * XFS_BLOCK_SIZE, XFS_BLOCK_SIZE);
        }
        if (error == 0)
                error = xfs_alloc_write_home(&t->alloc);
        if (error == 0)
                error = blkdev_flush(xm->dev);
        if (error != 0)
                home_failed(xm, error);
out:
        kmem_free(formats, (size_t)blocks * fsize);
        kmem_free(data, (size_t)blocks * XFS_BLOCK_SIZE);
        return error;
}

struct create_trans {
        struct free_trans t;
        struct dir_edit dir;
        struct inode_edit inode;        /* the new inode */
};

/*
 * Create name in directory dp as a regular file, directory or symlink,
 * as va->va_type says, returning its inode number. The caller checked
 * that dp may be written and holds nothing. EEXIST if the name is taken.
 * A volume with no free inode gets a new chunk first (new_chunk()).
 */
static int
create_inode(struct xfs_inode *dp, const char *name, const struct vattr *va,
    const char *target, uint64_t *inop)
{
        struct xfs_mount *xm = dp->mount;
        const uint64_t dino = dp->attr.va_nodeid;
        const size_t len = strlen(name);
        const unsigned ishift = xm->ag_shift + xm->inop_shift;
        const int mkdir = va->va_type == VDIR;
        const size_t target_len = target != NULL ? strlen(target) : 0;
        struct create_trans *c;
        struct dir_edit *d;
        struct inode_edit *n;
        struct dir_edit *dirs[1];
        struct inode_edit *inodes[1];
        struct timespec now;
        uint64_t ino = 0, old;
        uint32_t agino = 0, ag = 0;
        int error, durable = 0;

        if (xm->log == NULL)
                return EROFS;
        if (dp->attr.va_type != VDIR)
                return ENOTDIR;
        if (dp->afork_size != 0) {
                size_t acl_size;

                /* A default ACL must be inherited when a new inode is created. */
                error = xfs_attr_get(dp, XFS_ATTR_ROOT, "SGI_ACL_DEFAULT", NULL, 0, &acl_size);
                if (error != ENOENT)
                        return error == 0 ? EOPNOTSUPP : error;
        }
        if (va->va_type == VLNK) {
                if (target_len == 0)
                        return EINVAL;
                if (target_len > XFS_SYMLINK_MAX)
                        return ENAMETOOLONG;
        } else if (va->va_type != VREG && va->va_type != VDIR) {
                return EOPNOTSUPP;
        }
        if ((error = valid_name(name, len)) != 0)
                return error;
        /* A new directory's short-form header holds a four-byte parent. */
        if (mkdir && dino > UINT32_MAX)
                return EOPNOTSUPP;
        gethrestime(&now);
        if (!xfs_time_fits(xm, &now))
                return EOVERFLOW;
        c = kmem_zalloc(sizeof(*c), KM_SLEEP);
        d = &c->dir;
        n = &c->inode;
        mrupdate(&dp->rwlock);
        mutex_lock(&xm->log->lock);
        if ((error = dir_open(d, dp)) != 0)
                goto out;
        if (mkdir && xfs_be32(d->disk + 16) >= DIR_MAXLINK) {
                error = EMLINK;
                goto out;
        }
        error = dir_lookup(d, name, len, &old);
        if (error == 0)
                error = EEXIST;
        else if (error == ENOENT)
                error = dir_make_room(d, &c->t, name, len);
        if (error != 0)
                goto out;

        /*
         * An inode from the directory's group first, then the others;
         * with none free, a new chunk and then one of its inodes.
         */
        for (int pass = 0; pass < 2; pass++) {
                error = ENOSPC;
                for (uint32_t i = 0; i < xm->agcount && error == ENOSPC; i++) {
                        ag = (uint32_t)(((dino >> ishift) + i) % xm->agcount);
                        if ((error = xfs_alloc_begin(&c->t.alloc, xm, ag)) == 0 &&
                            (error = xfs_ialloc_begin(&c->t.alloc)) == 0)
                                error = xfs_ialloc_take(&c->t.alloc, &agino);
                }
                if (error != ENOSPC || pass == 1 ||
                    (error = new_chunk(xm, &c->t, dino)) != 0)
                        break;
        }
        if (error != 0)
                goto out;
        ino = (uint64_t)ag << ishift | agino;
        n->ino = ino;
        n->linked = 0;
        n->ddata = mkdir ? 6 : 0;
        if (ino == dino) {
                error = EIO;
                goto out;
        }
        if ((error = xfs_inode_home(xm, ino, &n->a)) != 0 ||
            (error = read_home_inode(xm, &n->a, n->disk)) != 0 ||
            (error = init_inode(xm, n->disk, va, &now, dino)) != 0 ||
            (error = dir_add(d, name, len, ino, entry_type(xfs_be16(n->disk + 2)))) != 0)
                goto out;
        if (va->va_type == VLNK) {
                store_be32(n->disk + 60, (uint32_t)target_len);
                if (target_len <= xm->inode_size - XFS_INODE_CORE) {
                        n->disk[5] = XFS_LOCAL;
                        n->ddata = (unsigned)target_len;
                        memcpy(n->disk + XFS_INODE_CORE, target, target_len);
                } else {
                        uint32_t agb, got;
                        uint64_t fsb;

                        if (xm->log->failed) {
                                error = EIO;
                                goto out;
                        }
                        error = xfs_alloc_alloc(&c->t.alloc, agino >> xm->inop_shift,
                            1, 1, &agb, &got);
                        if (error != 0)
                                goto out;
                        fsb = (uint64_t)ag << xm->ag_shift | agb;
                        encode_extent(n->disk + XFS_INODE_CORE, 0, fsb, 1, 0);
                        store_be32(n->disk + 68, 1);
                        store_be32(n->disk + 76, 1);
                        n->ddata = 16;

                        /* V4 stores the raw target. Flush it before publishing the fork. */
                        memset(c->t.disk, 0, XFS_BLOCK_SIZE);
                        memcpy(c->t.disk, target, target_len);
                        error = xfs_write_block(xm, fsb, c->t.disk);
                        if (error == 0)
                                error = blkdev_flush(xm->dev);
                        if (error != 0)
                                goto out;
                }
        }
        dir_touch(d, &now, mkdir);
        dirs[0] = d;
        inodes[0] = n;
        error = commit_names(xm, &c->t, dirs, 1, inodes, 1, 1, &durable);
out:
        if (durable) {
                dir_cache(d);
                *inop = ino;
        }
        mutex_unlock(&xm->log->lock);
        mrunlock(&dp->rwlock);
        dir_close(d);
        kmem_free(c, sizeof(*c));
        return error;
}

int
xfs_create_inode(struct xfs_inode *dp, const char *name, const struct vattr *va,
    uint64_t *inop)
{
        return create_inode(dp, name, va, NULL, inop);
}

int
xfs_create_symlink(struct xfs_inode *dp, const char *name, const struct vattr *va,
    const char *target, uint64_t *inop)
{
        return create_inode(dp, name, va, target, inop);
}

/* Whether the cached regular file or symlink may lose or gain a link. */
static int
plain_file(const struct inode_edit *e, const struct xfs_inode *ip)
{
        const int symlink = ip->attr.va_type == VLNK;

        if ((xfs_be16(e->disk + 2) & S_IFMT) != (symlink ? S_IFLNK : S_IFREG) ||
            xfs_be32(e->disk + 16) != ip->attr.va_nlink)
                return EIO;
        if ((xfs_be16(e->disk + 90) & (DIFLAG_IMMUTABLE | DIFLAG_APPEND)) != 0)
                return EPERM;
        if (e->disk[82] != 0 && e->disk[83] != XFS_LOCAL)
                return EOPNOTSUPP;
        if (e->disk[5] != XFS_EXTENTS &&
            (symlink ? e->disk[5] != XFS_LOCAL : e->disk[5] != XFS_BTREE ||
            xfs_be16(e->disk + XFS_INODE_CORE) != 1))
                return EOPNOTSUPP;
        return 0;
}

/* The live writer frees a V4 remote target together with its inode. */
static int
symlink_extent(struct xfs_mount *xm, uint64_t ino, const unsigned char *disk,
    struct xfs_extent *ex)
{
        const unsigned ishift = xm->ag_shift + xm->inop_shift;

        xfs_decode_extent(disk + XFS_INODE_CORE, ex);
        if (xfs_be32(disk + 76) != 1 || xfs_be64(disk + 64) != 1 ||
            ex->start != 0 || ex->count != 1 || ex->unwritten)
                return EIO;
        return (ex->disk >> xm->ag_shift) == (ino >> ishift) ? 0 : EOPNOTSUPP;
}

/* Take a link from e; at none it joins its unlinked bucket. */
static int
drop_link(struct inode_edit *e, struct free_trans *t, struct xfs_mount *xm,
    const struct timespec *now, int all)
{
        const uint32_t nlink = all ? 0 : xfs_be32(e->disk + 16) - 1;

        if (nlink == 0 && (xfs_be16(e->disk + 2) & S_IFMT) == S_IFLNK &&
            e->disk[5] == XFS_EXTENTS) {
                struct xfs_extent ex;
                int error = symlink_extent(xm, e->ino, e->disk, &ex);

                if (error != 0)
                        return error;
        }
        store_be32(e->disk + 16, nlink);
        store_time(xm, e->disk + 48, now);
        return nlink == 0 ? inode_unlink(e, t, xm) : 0;
}

struct remove_trans {
        struct free_trans t;
        struct dir_edit dir, child;
        struct inode_edit inode;
};

/*
 * Remove name from directory dp: a link to regular file ip, or with rmdir
 * set the empty directory ip, whose links all go. The caller holds
 * references to both and no locks. A file of another type, one with an
 * attribute fork outside the inode or a B+tree data fork, and a
 * short-form directory with eight-byte inode numbers fail with EOPNOTSUPP
 * for now.
 */
static int
remove_name(struct xfs_inode *dp, const char *name, struct xfs_inode *ip, int rmdir)
{
        struct xfs_mount *xm = dp->mount;
        const size_t len = strlen(name);
        struct xfs_inode *locks[2] = { dp, rmdir ? ip : NULL };
        struct remove_trans *c;
        struct dir_edit *dirs[1];
        struct inode_edit *inodes[1];
        struct timespec now;
        uint64_t found, parent;
        int error, durable = 0;

        if (xm->log == NULL)
                return EROFS;
        if (dp->attr.va_type != VDIR)
                return ENOTDIR;
        if ((error = valid_name(name, len)) != 0)
                return error;
        if (rmdir ? ip->attr.va_type != VDIR : ip->attr.va_type == VDIR)
                return rmdir ? ENOTDIR : EPERM;
        if (!rmdir && ip->attr.va_type != VREG && ip->attr.va_type != VLNK)
                return EOPNOTSUPP;
        if (ip == dp)
                return EINVAL;
        gethrestime(&now);
        if (!xfs_time_fits(xm, &now))
                return EOVERFLOW;
        c = kmem_zalloc(sizeof(*c), KM_SLEEP);
        lock_dirs(locks, 2);
        mutex_lock(&xm->log->lock);
        if ((error = dir_open(&c->dir, dp)) != 0 ||
            (error = dir_lookup(&c->dir, name, len, &found)) != 0)
                goto out;
        /* The name went to another file since the caller looked it up. */
        if (found != ip->attr.va_nodeid) {
                error = ENOENT;
                goto out;
        }
        if ((error = inode_open(&c->inode, xm, found)) != 0)
                goto out;
        if (rmdir) {
                if ((error = dir_open(&c->child, ip)) != 0 ||
                    (error = dir_parent(&c->child, &parent)) != 0)
                        goto out;
                if (parent != dp->attr.va_nodeid) {
                        error = EIO;
                        goto out;
                }
                if (!dir_is_empty(&c->child)) {
                        error = ENOTEMPTY;
                        goto out;
                }
                if ((xfs_be16(c->inode.disk + 90) & (DIFLAG_IMMUTABLE | DIFLAG_APPEND)) != 0) {
                        error = EPERM;
                        goto out;
                }
        } else if ((error = plain_file(&c->inode, ip)) != 0) {
                goto out;
        }
        if ((error = dir_remove(&c->dir, name, len, &found)) != 0 ||
            (error = drop_link(&c->inode, &c->t, xm, &now, rmdir)) != 0)
                goto out;
        dir_touch(&c->dir, &now, rmdir ? -1 : 0);
        dirs[0] = &c->dir;
        inodes[0] = &c->inode;
        error = commit_names(xm, &c->t, dirs, 1, inodes, 1, c->inode.linked, &durable);
out:
        if (durable) {
                dir_cache(&c->dir);
                ip->attr.va_nlink = xfs_be32(c->inode.disk + 16);
                ip->attr.va_ctime = now;
        }
        mutex_unlock(&xm->log->lock);
        unlock_dirs(locks, 2);
        dir_close(&c->dir);
        dir_close(&c->child);
        kmem_free(c, sizeof(*c));
        return error;
}

int
xfs_remove_inode(struct xfs_inode *dp, const char *name, struct xfs_inode *ip)
{
        return remove_name(dp, name, ip, 0);
}

int
xfs_rmdir_inode(struct xfs_inode *dp, const char *name, struct xfs_inode *ip)
{
        return remove_name(dp, name, ip, 1);
}

struct link_trans {
        struct free_trans t;
        struct dir_edit dir;
        struct inode_edit inode;
};

/*
 * Make name in directory dp another link to a regular file or symlink.
 * The caller holds references to both and no locks.
 */
int
xfs_link_inode(struct xfs_inode *dp, const char *name, struct xfs_inode *ip)
{
        struct xfs_mount *xm = dp->mount;
        const size_t len = strlen(name);
        struct link_trans *c;
        struct dir_edit *dirs[1];
        struct inode_edit *inodes[1];
        struct timespec now;
        uint64_t found;
        int error, durable = 0;

        if (xm->log == NULL)
                return EROFS;
        if (dp->attr.va_type != VDIR)
                return ENOTDIR;
        if ((error = valid_name(name, len)) != 0)
                return error;
        if (ip->attr.va_type == VDIR)
                return EPERM;
        if (ip->attr.va_type != VREG && ip->attr.va_type != VLNK)
                return EOPNOTSUPP;
        gethrestime(&now);
        if (!xfs_time_fits(xm, &now))
                return EOVERFLOW;
        c = kmem_zalloc(sizeof(*c), KM_SLEEP);
        mrupdate(&dp->rwlock);
        mutex_lock(&xm->log->lock);
        if ((error = dir_open(&c->dir, dp)) != 0)
                goto out;
        error = dir_lookup(&c->dir, name, len, &found);
        if (error == 0)
                error = EEXIST;
        else if (error == ENOENT)
                error = inode_open(&c->inode, xm, ip->attr.va_nodeid);
        if (error == EIO && ip->attr.va_nlink == 0)
                error = ENOENT;         /* removed, and only open */
        if (error == 0)
                error = plain_file(&c->inode, ip);
        if (error == 0 && xfs_be32(c->inode.disk + 16) >= DIR_MAXLINK)
                error = EMLINK;
        if (error == 0)
                error = dir_make_room(&c->dir, &c->t, name, len);
        if (error == 0)
                error = dir_add(&c->dir, name, len, ip->attr.va_nodeid,
                    entry_type(xfs_be16(c->inode.disk + 2)));
        if (error != 0)
                goto out;
        store_be32(c->inode.disk + 16, xfs_be32(c->inode.disk + 16) + 1);
        store_time(xm, c->inode.disk + 48, &now);
        dir_touch(&c->dir, &now, 0);
        dirs[0] = &c->dir;
        inodes[0] = &c->inode;
        error = commit_names(xm, &c->t, dirs, 1, inodes, 1, 0, &durable);
out:
        if (durable) {
                dir_cache(&c->dir);
                ip->attr.va_nlink = xfs_be32(c->inode.disk + 16);
                ip->attr.va_ctime = now;
        }
        mutex_unlock(&xm->log->lock);
        mrunlock(&dp->rwlock);
        dir_close(&c->dir);
        kmem_free(c, sizeof(*c));
        return error;
}

/*
 * Whether directory ino lies below directory top: walk the ".." of each
 * directory from ino to the root. The caller holds the rename mutex, so
 * no directory moves meanwhile.
 */
static int
below(struct xfs_mount *xm, uint64_t ino, uint64_t top, struct dir_edit *scratch)
{
        for (unsigned depth = 0; ; depth++) {
                struct xfs_inode *ip;
                uint64_t parent;
                int error;

                if (ino == top)
                        return 1;
                if (ino == xm->root)
                        return 0;
                if (depth > 4096)
                        return -EIO;
                if ((error = xfs_read_inode(xm, ino, &ip)) != 0)
                        return -error;
                mutex_lock(&xm->log->lock);
                error = ip->attr.va_type != VDIR ? EIO : dir_open(scratch, ip);
                if (error == 0)
                        error = dir_parent(scratch, &parent);
                mutex_unlock(&xm->log->lock);
                dir_close(scratch);
                xfs_free_inode(ip);
                if (error != 0)
                        return -error;
                if (parent == ino)
                        return -EIO;
                ino = parent;
        }
}

struct rename_trans {
        struct free_trans t;
        struct dir_edit sdir, tdir, moved, victim;
        struct inode_edit source, target;
};

/*
 * Rename sname in sdp, which names sip, to tname in tdp, which names tip
 * or (tip NULL) nothing. The caller holds references to all of them and
 * no locks, and checked that they are not the same file. A directory
 * moves only to an empty directory or a new name, and never below
 * itself; a file replaces only a file.
 */
int
xfs_rename_inode(struct xfs_inode *sdp, const char *sname, struct xfs_inode *sip,
    struct xfs_inode *tdp, const char *tname, struct xfs_inode *tip)
{
        struct xfs_mount *xm = sdp->mount;
        const size_t slen = strlen(sname), tlen = strlen(tname);
        const int isdir = sip->attr.va_type == VDIR;
        const int moving = isdir && sdp != tdp;
        struct xfs_inode *locks[4] = { sdp, tdp, moving ? sip : NULL,
                tip != NULL && tip->attr.va_type == VDIR ? tip : NULL };
        struct rename_trans *c;
        struct dir_edit *sd, *td, *dirs[3];
        struct inode_edit *inodes[2];
        struct timespec now;
        unsigned ndirs = 0, ninodes = 0;
        uint64_t found, parent;
        int error, durable = 0, below_it;

        if (xm->log == NULL)
                return EROFS;
        if (sdp->attr.va_type != VDIR || tdp->attr.va_type != VDIR)
                return ENOTDIR;
        if ((error = valid_name(sname, slen)) != 0 || (error = valid_name(tname, tlen)) != 0)
                return error;
        if (sip == sdp || sip == tdp || tip == sdp || tip == tdp)
                return EINVAL;
        if (tip != NULL && (tip->attr.va_type == VDIR) != isdir)
                return isdir ? ENOTDIR : EISDIR;
        if (!isdir && sip->attr.va_type != VREG && sip->attr.va_type != VLNK)
                return EOPNOTSUPP;
        if (tip != NULL && !isdir && tip->attr.va_type != VREG && tip->attr.va_type != VLNK)
                return EOPNOTSUPP;
        gethrestime(&now);
        if (!xfs_time_fits(xm, &now))
                return EOVERFLOW;
        c = kmem_zalloc(sizeof(*c), KM_SLEEP);
        sd = &c->sdir;
        td = sdp == tdp ? sd : &c->tdir;
        mutex_lock(&xm->log->rename);
        if (moving) {
                below_it = below(xm, tdp->attr.va_nodeid, sip->attr.va_nodeid, &c->moved);
                if (below_it != 0) {
                        mutex_unlock(&xm->log->rename);
                        dir_close(&c->moved);
                        kmem_free(c, sizeof(*c));
                        return below_it < 0 ? -below_it : EINVAL;
                }
        }
        lock_dirs(locks, 4);
        mutex_lock(&xm->log->lock);
        if ((error = dir_open(sd, sdp)) != 0 ||
            (td != sd && (error = dir_open(td, tdp)) != 0) ||
            (error = dir_lookup(sd, sname, slen, &found)) != 0)
                goto out;
        if (found != sip->attr.va_nodeid) {
                error = ENOENT;
                goto out;
        }
        error = dir_lookup(td, tname, tlen, &found);
        if (error == 0 && (tip == NULL || found != tip->attr.va_nodeid))
                error = EEXIST;         /* the target changed since the lookup */
        else if (error == ENOENT && tip == NULL)
                error = 0;
        if (error != 0)
                goto out;

        /* A new name may need room first, in a transaction of its own. */
        if (tip == NULL && (error = dir_make_room(td, &c->t, tname, tlen)) != 0)
                goto out;
        if ((error = inode_open(&c->source, xm, sip->attr.va_nodeid)) != 0)
                goto out;
        if (!isdir && (error = plain_file(&c->source, sip)) == EOPNOTSUPP)
                error = 0;      /* a rename keeps the forks as they are */
        if (error != 0)
                goto out;
        if (moving) {
                if ((error = dir_open(&c->moved, sip)) != 0 ||
                    (error = dir_parent(&c->moved, &parent)) != 0)
                        goto out;
                if (parent != sdp->attr.va_nodeid) {
                        error = EIO;
                        goto out;
                }
                if (tdp->attr.va_nlink >= DIR_MAXLINK && tip == NULL) {
                        error = EMLINK;
                        goto out;
                }
        }
        if (tip != NULL) {
                if ((error = inode_open(&c->target, xm, tip->attr.va_nodeid)) != 0)
                        goto out;
                if (isdir) {
                        if ((error = dir_open(&c->victim, tip)) != 0)
                                goto out;
                        if (!dir_is_empty(&c->victim)) {
                                error = ENOTEMPTY;
                                goto out;
                        }
                } else if ((error = plain_file(&c->target, tip)) != 0) {
                        goto out;
                }
        }

        /* The new name first, then the old one goes. */
        error = tip != NULL ?
            dir_replace(td, tname, tlen, sip->attr.va_nodeid, entry_type(xfs_be16(c->source.disk +
            2))) :
            dir_add(td, tname, tlen, sip->attr.va_nodeid, entry_type(xfs_be16(c->source.disk + 2)));
        if (error == 0)
                error = dir_remove(sd, sname, slen, &found);
        if (error == 0 && moving)
                error = dir_set_parent(&c->moved, tdp->attr.va_nodeid);
        if (error == 0 && tip != NULL)
                error = drop_link(&c->target, &c->t, xm, &now, isdir);
        if (error != 0)
                goto out;
        dir_touch(sd, &now, -moving);
        if (td != sd)
                dir_touch(td, &now, moving - (tip != NULL && isdir));
        else
                dir_touch(sd, &now, -(tip != NULL && isdir));
        dirs[ndirs++] = sd;
        if (td != sd)
                dirs[ndirs++] = td;
        if (moving) {
                store_time(xm, c->moved.disk + 48, &now);
                dirs[ndirs++] = &c->moved;
        } else {
                store_time(xm, c->source.disk + 48, &now);
                inodes[ninodes++] = &c->source;
        }
        if (tip != NULL)
                inodes[ninodes++] = &c->target;
        error = commit_names(xm, &c->t, dirs, ndirs, inodes, ninodes,
            tip != NULL && c->target.linked, &durable);
out:
        if (durable) {
                dir_cache(sd);
                if (td != sd)
                        dir_cache(td);
                if (moving)
                        dir_cache(&c->moved);
                sip->attr.va_ctime = now;
                if (tip != NULL) {
                        tip->attr.va_nlink = xfs_be32(c->target.disk + 16);
                        tip->attr.va_ctime = now;
                }
        }
        mutex_unlock(&xm->log->lock);
        unlock_dirs(locks, 4);
        mutex_unlock(&xm->log->rename);
        dir_close(&c->sdir);
        dir_close(&c->tdir);
        dir_close(&c->moved);
        dir_close(&c->victim);
        kmem_free(c, sizeof(*c));
        return error;
}

/*
 * Free the blocks of an empty directory.
 * The size and extent map go to zero in the same checkpoint as the
 * buffer cancellations and free-space changes. A fork spread across
 * allocation groups stays on the unlinked list for recovery.
 */
#define DIR_FREE_BLOCKS 64

static int
free_metadata_fork(struct xfs_mount *xm, uint64_t ino, const struct xfs_inode_addr *a,
    struct free_trans *t, unsigned fork_size,
    unsigned char (*cancel)[XFS_BUF_FORMAT_BYTES(XFS_BLOCK_SIZE)])
{
        const unsigned fs_basic = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        const uint32_t agmask = (uint32_t)((UINT64_C(1) << xm->ag_shift) - 1);
        unsigned char *disk = t->disk;
        struct xfs_bmap *b = &t->bmap;
        size_t count = 0, payload;
        uint64_t total = 0;
        uint32_t ag;
        unsigned n = 0;
        int error, bytes, begun = 1;

        error = xfs_bmap_load(b, xm, disk, fork_size);
        if (error != 0)
                goto out;
        if (b->n == 0) {
                error = EIO;
                goto out;
        }
        ag = (uint32_t)(b->rec[0].disk >> xm->ag_shift);
        for (unsigned i = 0; i < b->n; i++) {
                const struct xfs_extent *ex = &b->rec[i];

                if (ex->disk >> xm->ag_shift != ag || ex->unwritten) {
                        error = EOPNOTSUPP;
                        goto out;
                }
                total += ex->count;
        }
        if (total + b->nleaves != xfs_be64(disk + 64)) {
                error = EIO;
                goto out;
        }
        if (total > DIR_FREE_BLOCKS) {
                error = EOPNOTSUPP;
                goto out;
        }
        if ((error = xfs_alloc_begin(&t->alloc, xm, ag)) != 0)
                goto out;
        bytes = xfs_log_encode_inode(t->format, sizeof(t->format), ino, a->cluster,
            a->cluster_blocks, a->cluster_offset);
        if (bytes < 0) {
                error = EINVAL;
                goto out;
        }
        t->vectors[count++] = (struct xfs_log_vector){ t->format, XFS_LOG_INODE_FORMAT };
        t->vectors[count++] = (struct xfs_log_vector){ t->core, XFS_DINODE_CORE };
        payload = XFS_LOG_CHECKPOINT_OVERHEAD + 2 * XFS_LOG_OP_SIZE + XFS_LOG_INODE_FORMAT +
            XFS_DINODE_CORE;
        for (unsigned i = 0; i < b->n; i++) {
                const struct xfs_extent *ex = &b->rec[i];

                if ((error = xfs_alloc_free(&t->alloc, (uint32_t)ex->disk & agmask,
                    ex->count)) != 0)
                        goto out;
                for (uint32_t j = 0; j < ex->count; j++, n++) {
                        uint64_t bno;
                        int cbytes;

                        if ((error = xfs_fsblock(xm, ex->disk + j, 1, &bno)) != 0)
                                goto out;
                        cbytes = xfs_log_encode_cancel_buffer(cancel[n], sizeof(cancel[n]),
                            bno * fs_basic, fs_basic);
                        if (cbytes < 0) {
                                error = EINVAL;
                                goto out;
                        }
                        t->vectors[count++] = (struct xfs_log_vector){ cancel[n],
                                (size_t)cbytes };
                        payload += XFS_LOG_OP_SIZE + (size_t)cbytes;
                }
        }
        /* Drop the extent map too; the same checkpoint cancels all its blocks. */
        b->n = 0;
        store_be32(disk + 56, 0);
        store_be32(disk + 60, 0);
        store_be32(disk + 64, 0);
        store_be32(disk + 68, b->nleaves);
        if ((error = xfs_bmap_plan(b, disk, &t->alloc, &begun, 0)) != 0 ||
            (error = xfs_bmap_log(b, t->vectors, &count, &payload)) != 0)
                goto out;
        xfs_log_swap_core(t->core, disk, xm->native);
        if ((error = commit_alloc(xm, &t->alloc, t->vectors, count, payload, 0)) != 0)
                goto out;
        error = write_home(xm, a->bno * fs_basic, XFS_BLOCK_SIZE, a->offset, disk,
            xm->inode_size);
        if (error == 0)
                error = xfs_alloc_write_home(&t->alloc);
        if (error == 0)
                error = blkdev_flush(xm->dev);
        if (error != 0)
                home_failed(xm, error);
out:
        xfs_bmap_release(b);
        return error;
}

struct ifree_trans {
        struct free_trans t;            /* the inode in t.disk */
        unsigned char prev[XFS_BLOCK_SIZE];     /* the one before it on its list */
        struct link_item links[2];
        unsigned char cancel[DIR_FREE_BLOCKS][XFS_BUF_FORMAT_BYTES(XFS_BLOCK_SIZE)];
};

/*
 * Free regular file or directory ip, which has no links and which
 * nothing holds: a file's blocks one extent at a time, as a truncation,
 * or a directory's one block; then the inode in one transaction that
 * marks it free in the inode B+tree, takes it off its unlinked list and
 * logs its free core. A failure leaves it on the list for recovery to
 * reclaim.
 */
int
xfs_free_unlinked(struct xfs_inode *ip)
{
        struct xfs_mount *xm = ip->mount;
        const uint64_t ino = ip->attr.va_nodeid;
        const unsigned fs_basic = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        const unsigned ishift = xm->ag_shift + xm->inop_shift;
        const uint64_t agmask = (UINT64_C(1) << ishift) - 1;
        const uint32_t agino = (uint32_t)(ino & agmask);
        const int dir = ip->attr.va_type == VDIR;
        const int symlink = ip->attr.va_type == VLNK;
        const unsigned type = dir ? S_IFDIR : symlink ? S_IFLNK : S_IFREG;
        struct xfs_inode_addr a, pa;
        struct ifree_trans *c;
        struct free_trans *t;
        struct timespec now;
        uint32_t next, head, prev = NULL_AGINO;
        size_t count = 0, payload;
        int error;

        if (xm->log == NULL)
                return EROFS;
        if (ip->attr.va_type != VREG && !dir && !symlink)
                return EOPNOTSUPP;
        if ((error = xfs_inode_home(xm, ino, &a)) != 0)
                return error;
        gethrestime(&now);
        c = kmem_alloc(sizeof(*c), KM_SLEEP);
        t = &c->t;
        mrupdate(&ip->rwlock);
        mutex_lock(&xm->log->lock);
        if ((error = read_home_inode(xm, &a, t->disk)) != 0)
                goto out;
        if (xfs_be16(t->disk) != XFS_INODE_MAGIC || t->disk[4] != 2 ||
            (xfs_be16(t->disk + 2) & S_IFMT) != type ||
            xfs_be32(t->disk + 16) != 0) {
                error = EIO;
                goto out;
        }
        /* Finish an accepted unlink even if the clock has since gone out of range. */
        if (!xfs_time_fits(xm, &now) &&
            (error = xfs_inode_time(xm, t->disk + 48, &now)) != 0)
                goto out;
        if (dir) {
                if ((t->disk[5] == XFS_EXTENTS || t->disk[5] == XFS_BTREE) &&
                    xfs_be32(t->disk + 76) != 0)
                        error = free_metadata_fork(xm, ino, &a, t, ip->fork_size, c->cancel);
                else if (t->disk[5] != XFS_LOCAL && t->disk[5] != XFS_EXTENTS)
                        error = EOPNOTSUPP;
                if (error == 0) {
                        ip->format = XFS_EXTENTS;
                        ip->nextents = 0;
                }
        } else if (!symlink) {
                if (xfs_be64(t->disk + 56) != 0)
                        error = truncate_inode(ip, &a, t->disk, 0, &now);
                while (error == 0 && xfs_be32(t->disk + 76) != 0) {
                        error = free_last_extent(xm, ino, &a, t, 0, ip->fork_size);
                        if (error == 0) {
                                ip->nextents = xfs_be32(t->disk + 76);
                                ip->format = t->disk[5];
                                memcpy(ip->fork, t->disk + XFS_INODE_CORE, ip->fork_size);
                        }
                }
        }
        if (error == 0 && !symlink && xfs_be64(t->disk + 64) != 0)
                error = EIO;
        if (error != 0)
                goto out;

        if ((error = xfs_alloc_begin(&t->alloc, xm, (uint32_t)(ino >> ishift))) != 0 ||
            (error = xfs_ialloc_begin(&t->alloc)) != 0 ||
            (error = xfs_ialloc_give(&t->alloc, agino)) != 0)
                goto out;
        payload = XFS_LOG_CHECKPOINT_OVERHEAD + 2 * XFS_LOG_OP_SIZE +
            XFS_LOG_INODE_FORMAT + XFS_DINODE_CORE;
        if (xfs_log_encode_inode(t->format, sizeof(t->format), ino, a.cluster,
            a.cluster_blocks, a.cluster_offset) < 0) {
                error = EINVAL;
                goto out;
        }
        t->vectors[count++] = (struct xfs_log_vector){ t->format, XFS_LOG_INODE_FORMAT };
        t->vectors[count++] = (struct xfs_log_vector){ t->core, XFS_DINODE_CORE };

        /* A symlink keeps its target until the checkpoint that frees its inode. */
        if (symlink && t->disk[5] == XFS_EXTENTS) {
                struct xfs_extent ex;
                uint64_t bno;
                int bytes;

                if ((error = symlink_extent(xm, ino, t->disk, &ex)) != 0 ||
                    (error = xfs_fsblock(xm, ex.disk, 1, &bno)) != 0 ||
                    (error = xfs_alloc_free(&t->alloc,
                    (uint32_t)(ex.disk & ((UINT64_C(1) << xm->ag_shift) - 1)), 1)) != 0)
                        goto out;
                bytes = xfs_log_encode_cancel_buffer(c->cancel[0], sizeof(c->cancel[0]),
                    bno * fs_basic, fs_basic);
                if (bytes < 0) {
                        error = EINVAL;
                        goto out;
                }
                t->vectors[count++] = (struct xfs_log_vector){ c->cancel[0], (size_t)bytes };
                payload += XFS_LOG_OP_SIZE + (size_t)bytes;
        } else if (symlink && (t->disk[5] != XFS_LOCAL || xfs_be64(t->disk + 64) != 0)) {
                error = EOPNOTSUPP;
                goto out;
        }

        /* Off the list: the bucket or the inode before it skips it. */
        next = xfs_be32(t->disk + DI_NEXT);
        head = xfs_iunlink_head(&t->alloc, agino);
        if (head == agino) {
                xfs_iunlink_set_head(&t->alloc, agino, next);
        } else {
                uint32_t cur = head;

                for (uint64_t steps = 0;; steps++) {
                        if (cur == NULL_AGINO || steps > agmask) {
                                error = EIO;
                                goto out;
                        }
                        if ((error = xfs_inode_home(xm, (ino & ~agmask) | cur, &pa)) != 0 ||
                            (error = read_home_inode(xm, &pa, c->prev)) != 0)
                                goto out;
                        if (xfs_be16(c->prev) != XFS_INODE_MAGIC) {
                                error = EIO;
                                goto out;
                        }
                        if (xfs_be32(c->prev + DI_NEXT) == agino)
                                break;
                        cur = xfs_be32(c->prev + DI_NEXT);
                }
                prev = cur;
                store_be32(c->prev + DI_NEXT, next);
                if ((error = log_link(&c->links[1], &pa, c->prev, t->vectors, &count,
                    &payload)) != 0)
                        goto out;
        }

        /* The free core: no mode, links, size or blocks, and no forks. */
        store_be16(t->disk + 2, 0);
        t->disk[5] = XFS_EXTENTS;
        memset(t->disk + 6, 0, 2);
        memset(t->disk + 16, 0, 4);
        memset(t->disk + 56, 0, 30);
        t->disk[82] = 0;
        t->disk[83] = XFS_EXTENTS;
        memset(t->disk + 84, 0, 8);
        store_time(xm, t->disk + 48, &now);
        store_be32(t->disk + DI_NEXT, NULL_AGINO);
        memset(t->disk + XFS_INODE_CORE, 0, xm->inode_size - XFS_INODE_CORE);
        xfs_log_swap_core(t->core, t->disk, xm->native);
        if ((error = log_link(&c->links[0], &a, t->disk, t->vectors, &count, &payload)) != 0 ||
            (error = commit_alloc(xm, &t->alloc, t->vectors, count, payload, 0)) != 0)
                goto out;
        /* The checkpoint is durable; a failure from here on needs recovery. */
        error = write_home(xm, a.bno * fs_basic, XFS_BLOCK_SIZE, a.offset, t->disk,
            xm->inode_size);
        if (error == 0 && prev != NULL_AGINO)
                error = write_home(xm, pa.bno * fs_basic, XFS_BLOCK_SIZE, pa.offset + DI_NEXT,
                    c->prev + DI_NEXT, 4);
        if (error == 0)
                error = xfs_alloc_write_home(&t->alloc);
        if (error == 0)
                error = blkdev_flush(xm->dev);
        if (error != 0)
                home_failed(xm, error);
out:
        mutex_unlock(&xm->log->lock);
        if (ip->vp != NULL && !dir && !symlink)
                (void)pvn_trunc(ip->vp, 0);
        mrunlock(&ip->rwlock);
        kmem_free(c, sizeof(*c));
        return error;
}
