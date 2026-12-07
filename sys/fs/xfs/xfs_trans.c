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
 * Change the mode, owner, group or times of an inode. Every change sets
 * the change time to now. A size change is not written yet. Times outside
 * the stock range fail with EOVERFLOW before anything changes.
 */
int
xfs_setattr_inode(struct xfs_inode *ip, const struct vattr *va)
{
        struct xfs_mount *xm = ip->mount;
        const uint64_t ino = ip->attr.va_nodeid;
        unsigned char disk[XFS_DINODE_CORE];
        struct xfs_inode_addr a;
        struct timespec now;
        struct buf *bp;
        int error;

        if (xm->log == NULL)
                return EROFS;
        if ((va->va_mask & AT_SIZE) != 0)
                return EOPNOTSUPP;
        gethrestime(&now);
        if (!time_fits(&now) ||
            ((va->va_mask & AT_ATIME) != 0 && !time_fits(&va->va_atime)) ||
            ((va->va_mask & AT_MTIME) != 0 && !time_fits(&va->va_mtime)))
                return EOVERFLOW;
        if ((error = xfs_inode_home(xm, ino, &a)) != 0)
                return error;

        mutex_lock(&xm->log->lock);
        error = bread(xm->dev, a.bno * (XFS_BLOCK_SIZE / xm->dev->bd_secsize),
            XFS_BLOCK_SIZE, &bp);
        if (error != 0)
                goto out;
        memcpy(disk, (const unsigned char *)bp->b_data + a.offset, sizeof(disk));
        brelse(bp);
        if (xfs_be16(disk) != XFS_INODE_MAGIC || disk[4] != 2 ||
            (xfs_be16(disk + 2) & 07777) != ip->attr.va_mode ||
            xfs_be32(disk + 16) != ip->attr.va_nlink) {
                error = EIO;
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
        return error;
}
