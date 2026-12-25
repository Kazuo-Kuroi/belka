/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* XFS V4 and Belka native geometry, inodes and mappings. */
#include <sys/blkdev.h>
#include <sys/buf.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/mkdev.h>
#include <sys/stat.h>
#include <sys/systm.h>

#include "fs/xfs/xfs.h"

#define XFS_BMAP_MAGIC  0x424d4150

static int
fsblock(struct xfs_mount *xm, uint64_t fsb, uint32_t count, uint64_t *bno)
{
        uint64_t group = fsb >> xm->ag_shift;
        uint64_t agb = fsb & ((UINT64_C(1) << xm->ag_shift) - 1);

        if (group >= xm->agcount || agb * XFS_BLOCK_SIZE < 4 * xm->sector_size ||
            agb >= xm->agblocks || count > xm->agblocks - agb)
                return EIO;
        *bno = group * xm->agblocks + agb;
        if (*bno >= xm->blocks || count > xm->blocks - *bno)
                return EIO;
        return 0;
}

int
xfs_bread(struct xfs_mount *xm, uint64_t fsb, struct buf **bp)
{
        uint64_t bno;
        int error = fsblock(xm, fsb, 1, &bno);

        if (error != 0)
                return error;
        return bread(xm->dev, bno * (XFS_BLOCK_SIZE / xm->dev->bd_secsize),
            XFS_BLOCK_SIZE, bp);
}

/*
 * Where inode ino lives: its block and offset, and the inode cluster that
 * stock writers name in its log items. A cluster is 8 KiB of inodes
 * counted from the start of their 64-inode chunk, which the inode
 * alignment feature places on a 64-inode boundary.
 */
int
xfs_inode_home(struct xfs_mount *xm, uint64_t ino, struct xfs_inode_addr *a)
{
        const unsigned ashift = xm->ag_shift + xm->inop_shift;
        const uint64_t ag = ino >> ashift;
        const uint32_t agino = (uint32_t)(ino & ((UINT64_C(1) << ashift) - 1));
        const uint32_t per = XFS_INODE_CLUSTER / xm->inode_size;
        const uint32_t chunk = agino & ~UINT32_C(63);
        const uint32_t first = chunk + (agino - chunk) / per * per;
        uint64_t start;
        int error;

        if (!xm->inode_align || per == 0 || (per & (per - 1)) != 0)
                return EOPNOTSUPP;
        a->offset = (agino & ((1u << xm->inop_shift) - 1)) * xm->inode_size;
        if ((error = fsblock(xm, ino >> xm->inop_shift, 1, &a->bno)) != 0 ||
            (error = fsblock(xm, (ag << xm->ag_shift) | (first >> xm->inop_shift),
                XFS_INODE_CLUSTER / XFS_BLOCK_SIZE, &start)) != 0)
                return error;
        a->cluster = start * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        a->cluster_blocks = XFS_INODE_CLUSTER / XFS_LOG_BASIC;
        a->cluster_offset = (agino - first) * xm->inode_size;
        return 0;
}

int
xfs_read_blocks(struct xfs_mount *xm, uint64_t fsb, uint32_t count, void *dst)
{
        uint64_t bno;
        uint32_t sectors = XFS_BLOCK_SIZE / xm->dev->bd_secsize;
        int error = fsblock(xm, fsb, count, &bno);

        if (error != 0)
                return error;
        return blkdev_read(xm->dev, bno * sectors, dst, (size_t)count * sectors);
}

int
xfs_read_block(struct xfs_mount *xm, uint64_t fsb, void *dst)
{
        return xfs_read_blocks(xm, fsb, 1, dst);
}

/* The linear block of filesystem block fsb, for a run of count. */
int
xfs_fsblock(struct xfs_mount *xm, uint64_t fsb, uint32_t count, uint64_t *bno)
{
        return fsblock(xm, fsb, count, bno);
}

/*
 * Write data directly after dropping any buffer-cache copies of the blocks
 * from their earlier use as metadata. A run stays within one AG.
 */
int
xfs_write_blocks(struct xfs_mount *xm, uint64_t fsb, uint32_t count,
    const void *src)
{
        uint64_t bno;
        uint32_t sectors = XFS_BLOCK_SIZE / xm->dev->bd_secsize;
        int error = fsblock(xm, fsb, count, &bno);

        if (error != 0)
                return error;
        for (uint32_t i = 0; i < count; i++)
                binvalblk(xm->dev, (daddr_t)((bno + i) * sectors));
        return blkdev_write(xm->dev, bno * sectors, src, (size_t)count * sectors);
}

/*
 * Start a read (read nonzero) or write of count blocks from fsb with bp,
 * which the caller has set up with bioinit() and perhaps b_iodone; it
 * ends with biodone(bp). A write drops buffer-cache copies first, as
 * xfs_write_blocks() does. 0, or an errno value if nothing was started.
 */
int
xfs_start_blocks(struct xfs_mount *xm, uint64_t fsb, uint32_t count, void *data,
    int read, struct buf *bp)
{
        uint64_t bno;
        uint32_t sectors = XFS_BLOCK_SIZE / xm->dev->bd_secsize;
        int error = fsblock(xm, fsb, count, &bno);

        if (error != 0)
                return error;
        if (!read)
                for (uint32_t i = 0; i < count; i++)
                        binvalblk(xm->dev, (daddr_t)((bno + i) * sectors));
        bp->b_dev = xm->dev;
        bp->b_blkno = (daddr_t)(bno * sectors);
        bp->b_data = data;
        bp->b_bcount = (size_t)count * XFS_BLOCK_SIZE;
        bp->b_ioflags = read ? BIO_READ : 0;
        blkdev_strategy(bp);
        return 0;
}

int
xfs_write_block(struct xfs_mount *xm, uint64_t fsb, const void *src)
{
        return xfs_write_blocks(xm, fsb, 1, src);
}

/* Native superblocks carry the same format, identity and geometry in every AG. */
static int
native_ag_superblocks(struct xfs_mount *xm, const unsigned char *primary)
{
        struct blkdev *dev = xm->dev;
        const unsigned sectors = XFS_BLOCK_SIZE / dev->bd_secsize;

        for (uint32_t ag = 1; ag < xm->agcount; ag++) {
                struct buf *bp;
                const unsigned char *p;
                int error;

                error = bread(dev, (uint64_t)ag * xm->agblocks * sectors, dev->bd_secsize,
                    &bp);
                if (error != 0)
                        return error;
                p = bp->b_data;
                if (xfs_be32(p) != XFS_SB_BELKA || memcmp(p + 32, xm->uuid, 16) != 0 ||
                    xfs_be32(p + 4) != XFS_BLOCK_SIZE || xfs_be64(p + 8) != xm->blocks ||
                    memcmp(p + 48, primary + 48, 8) != 0 ||
                    memcmp(p + 84, primary + 84, 16) != 0 ||
                    memcmp(p + 100, primary + 100, 8) != 0 ||
                    p[192] != primary[192])
                        error = EINVAL;
                brelse(bp);
                if (error != 0) {
                        printf("xfs: %s: inconsistent Belka native superblock in AG %u\n",
                            dev->bd_name, ag);
                        return error;
                }
        }
        return 0;
}

int
xfs_super(struct xfs_mount *xm)
{
        struct blkdev *dev = xm->dev;
        struct buf *bp;
        const unsigned char *p;
        unsigned version;
        uint32_t features, magic;
        uint64_t log_block;
        int error;

        if (dev->bd_secsize != 512 && dev->bd_secsize != 4096)
                return EOPNOTSUPP;
        if ((error = bread(dev, 0, dev->bd_secsize, &bp)) != 0)
                return error;
        p = bp->b_data;
        error = EINVAL;
        magic = xfs_be32(p);
        xm->native = magic == XFS_SB_BELKA;
        if (!xm->native && magic != XFS_SB_MAGIC)
                goto out;
        version = xfs_be16(p + 100);
        if (magic == XFS_SB_MAGIC && (version & 15) == 5) {
                printf("xfs: %s: unsupported XFS on-disk format version 5\n",
                    dev->bd_name);
                error = EOPNOTSUPP;
                goto out;
        }
        features = xfs_be32(p + 200) | xfs_be32(p + 204);
        if ((version & 15) != 4 || (version & ~(XFS_V4_MASK | 15)) != 0 ||
            (version & (XFS_V4_LOGV2 | XFS_V4_DIRV2 | XFS_V4_NLINK)) !=
                (XFS_V4_LOGV2 | XFS_V4_DIRV2 | XFS_V4_NLINK) ||
            (features & ~XFS_V4_F2_MASK) != 0 ||
            (features != 0 && !(version & XFS_V4_MOREBITS)) ||
            xfs_be64(p + 16) != 0 || xfs_be16(p + 176) != 0 ||
            xfs_be32(p + 4) != XFS_BLOCK_SIZE || p[120] != 12 ||
            (p[121] != 9 && p[121] != 12) ||
            xfs_be16(p + 102) != (1u << p[121]) ||
            xfs_be16(p + 102) < dev->bd_secsize ||
            (xfs_be32(p + 196) > 1 && xfs_be32(p + 196) != xfs_be16(p + 102)) ||
            p[192] > 4) {
                error = EOPNOTSUPP;
                goto out;
        }
        xm->sector_size = xfs_be16(p + 102);
        xm->inode_size = xfs_be16(p + 104);
        xm->inop_shift = p[123];
        xm->ag_shift = p[124];
        xm->dir_shift = p[192];
        xm->ftype = (features & XFS_V4_FTYPE) != 0;
        xm->lazy_counts = (features & XFS_V4_LAZYSB) != 0;
        xm->inode_align = (version & XFS_V4_ALIGN) != 0;
        xm->blocks = xfs_be64(p + 8);
        xm->root = xfs_be64(p + 56);
        xm->agblocks = xfs_be32(p + 84);
        xm->agcount = xfs_be32(p + 88);
        xm->log_blocks = xfs_be32(p + 96);
        xm->icount = xfs_be64(p + 128);
        xm->ifree = xfs_be64(p + 136);
        xm->fdblocks = xfs_be64(p + 144);
        memcpy(xm->uuid, p + 32, sizeof(xm->uuid));
        if (p[126] != 0 || p[122] < 8 || p[122] > 11 ||
            xm->inode_size != (1u << p[122]) ||
            xm->inop_shift != 12 - p[122] ||
            xfs_be16(p + 106) != (1u << xm->inop_shift) ||
            xm->ag_shift == 0 || xm->ag_shift > 31 ||
            (UINT64_C(1) << (xm->ag_shift - 1)) >= xm->agblocks ||
            (UINT64_C(1) << xm->ag_shift) < xm->agblocks ||
            xm->agcount == 0 || xm->blocks == 0 || xm->log_blocks == 0 ||
            xm->blocks > dev->bd_nsectors / (XFS_BLOCK_SIZE / dev->bd_secsize) ||
            xm->blocks > INT64_MAX / (XFS_BLOCK_SIZE / 512) ||
            (xm->blocks - 1) / xm->agblocks + 1 != xm->agcount ||
            xm->root == 0 || xm->icount == 0 ||
            ((xm->icount - 1) >> xm->inop_shift) >= xm->blocks ||
            xm->ifree > xm->icount || xm->fdblocks > xm->blocks)
                goto out;
        error = fsblock(xm, xfs_be64(p + 48), xm->log_blocks, &log_block);
        if (error == 0) {
                xm->log_start = log_block;
                if (xm->native)
                        error = native_ag_superblocks(xm, p);
        }
out:
        brelse(bp);
        return error;
}

/* Locate an allocated inode through the AG inode B+tree. */
static int
inode_allocated(struct xfs_mount *xm, uint64_t ag, uint32_t agino)
{
        uint64_t agbase = ag * xm->agblocks;
        uint64_t base = ag << xm->ag_shift;
        uint64_t maxblock = xm->blocks - agbase;
        uint32_t block;
        unsigned depth;
        struct buf *bp;
        const unsigned char *p;
        int error;

        if (maxblock > xm->agblocks)
                maxblock = xm->agblocks;
        if (maxblock * XFS_BLOCK_SIZE < 4 * xm->sector_size)
                return EIO;
        error = bread(xm->dev, agbase * (XFS_BLOCK_SIZE / xm->dev->bd_secsize) +
            2 * (xm->sector_size / xm->dev->bd_secsize), xm->sector_size, &bp);
        if (error != 0)
                return error;
        p = bp->b_data;
        if (xfs_be32(p) != XFS_AGI_MAGIC || xfs_be32(p + 4) != 1 ||
            xfs_be32(p + 8) != ag || xfs_be32(p + 12) != maxblock) {
                brelse(bp);
                return EIO;
        }
        block = xfs_be32(p + 20);
        depth = xfs_be32(p + 24);
        brelse(bp);
        if (depth == 0 || depth > 8)
                return EIO;
        while (depth-- != 0) {
                enum xfs_inobt_result result;

                if (block == 0 || block >= maxblock)
                        return EIO;
                if ((error = xfs_bread(xm, base | block, &bp)) != 0)
                        return error;
                result = xfs_inobt_lookup(bp->b_data, depth, xm->inop_shift,
                    (uint32_t)maxblock, agino, &block);
                brelse(bp);
                if (result == XFS_INOBT_ALLOCATED)
                        return 0;
                if (result != XFS_INOBT_CHILD)
                        return EIO;
        }
        return EIO;
}

int
xfs_time_fits(const struct xfs_mount *xm, const struct timespec *ts)
{
        uint64_t raw;

        if (xm->native)
                return xfs_native_time_pack(ts->tv_sec, ts->tv_nsec, &raw) == 0;
        return ts->tv_sec >= INT32_MIN && ts->tv_sec <= INT32_MAX &&
            ts->tv_nsec >= 0 && ts->tv_nsec < 1000000000;
}

int
xfs_inode_time(const struct xfs_mount *xm, const unsigned char *p, struct timespec *ts)
{
        uint32_t sec;

        if (xm->native) {
                int64_t seconds;
                uint32_t nanoseconds;

                xfs_native_time_unpack(xfs_be64(p), &seconds, &nanoseconds);
                ts->tv_sec = seconds;
                ts->tv_nsec = nanoseconds;
                return 0;
        }
        sec = xfs_be32(p);
        ts->tv_sec = sec <= INT32_MAX ? (int64_t)sec :
            (int64_t)sec - (INT64_C(1) << 32);
        ts->tv_nsec = xfs_be32(p + 4);
        return ts->tv_nsec < 1000000000 ? 0 : EIO;
}

void
xfs_free_inode(struct xfs_inode *ip)
{
        kmem_free(ip, sizeof(*ip) + ip->literal_size);
}

int
xfs_read_inode(struct xfs_mount *xm, uint64_t ino, struct xfs_inode **ipp)
{
        unsigned ashift = xm->ag_shift + xm->inop_shift;
        uint64_t ag = ino >> ashift;
        uint64_t agino = ino & ((UINT64_C(1) << ashift) - 1);
        unsigned offset = (ino & ((1u << xm->inop_shift) - 1)) * xm->inode_size;
        unsigned literal = xm->inode_size - XFS_INODE_CORE;
        struct xfs_inode *ip;
        struct buf *bp;
        const unsigned char *p;
        unsigned fork_size, format, aformat = 0, anextents = 0;
        uint64_t size;
        uint32_t nextents;
        mode_t mode;
        enum vtype type;
        int error;

        if (ino == 0 || ag >= xm->agcount || agino > UINT32_MAX)
                return EIO;
        if ((error = inode_allocated(xm, ag, (uint32_t)agino)) != 0)
                return error;
        if ((error = xfs_bread(xm, ino >> xm->inop_shift, &bp)) != 0)
                return error;
        p = (const unsigned char *)bp->b_data + offset;
        error = EIO;
        if (xfs_be16(p) != 0x494e || xfs_be32(p + 16) == 0 ||
            xfs_be64(p + 56) > INT64_MAX || xfs_be64(p + 64) > xm->blocks ||
            xfs_be32(p + 96) != UINT32_MAX)
                goto out;
        if (p[4] != 2 || (xfs_be16(p + 90) & 1) != 0) {
                error = EOPNOTSUPP;
                goto out;
        }
        mode = xfs_be16(p + 2);
        format = p[5];
        size = xfs_be64(p + 56);
        nextents = xfs_be32(p + 76);
        fork_size = literal;
        if (p[82] != 0) {
                fork_size = (unsigned)p[82] * 8;
                anextents = xfs_be16(p + 80);
                aformat = p[83];
                if (fork_size >= literal)
                        goto out;
                /* Shape checks only; xfs_attr.c reads the records. */
                if (aformat == XFS_LOCAL) {
                        if (anextents != 0)
                                goto out;
                } else if (aformat == XFS_EXTENTS) {
                        if (anextents > (literal - fork_size) / 16)
                                goto out;
                } else if (aformat != XFS_BTREE || anextents == 0) {
                        goto out;
                }
        } else if (xfs_be16(p + 80) != 0) {
                goto out;
        }
        switch (mode & S_IFMT) {
        case S_IFDIR: type = VDIR; break;
        case S_IFLNK: type = VLNK; break;
        case S_IFREG: type = VREG; break;
        case S_IFCHR: type = VCHR; break;
        case S_IFBLK: type = VBLK; break;
        case S_IFIFO: type = VFIFO; break;
        case S_IFSOCK: type = VSOCK; break;
        default: goto out;
        }
        if (type != VDIR && type != VLNK && type != VREG) {
                /* Special files hold a 32-bit device number and no data. */
                if (format != XFS_DEV || fork_size < 4 || size != 0 ||
                    nextents != 0 || xfs_be64(p + 64) != 0)
                        goto out;
        } else if (format == XFS_LOCAL) {
                if (type == VREG || size > fork_size || nextents != 0)
                        goto out;
        } else if (format == XFS_EXTENTS) {
                if (nextents > fork_size / 16)
                        goto out;
        } else if (format != XFS_BTREE || nextents == 0) {
                goto out;
        }
        ip = kmem_zalloc(sizeof(*ip) + literal, KM_SLEEP);
        ip->mount = xm;
        mrinit(&ip->rwlock, "xfsinode");
        ip->literal_size = (uint16_t)literal;
        ip->fork_size = (uint16_t)fork_size;
        ip->format = (uint8_t)format;
        ip->nextents = nextents;
        if (p[82] != 0 && (aformat != XFS_EXTENTS || anextents != 0)) {
                /* An empty extent-form attribute fork only reserves space. */
                ip->afork_size = (uint16_t)(literal - fork_size);
                ip->aformat = (uint8_t)aformat;
                ip->anextents = anextents;
        }
        ip->attr.va_type = type;
        ip->attr.va_mode = mode & 07777;
        ip->attr.va_uid = xfs_be32(p + 8);
        ip->attr.va_gid = xfs_be32(p + 12);
        ip->attr.va_nlink = xfs_be32(p + 16);
        ip->attr.va_nodeid = ino;
        ip->attr.va_size = (off_t)size;
        ip->attr.va_nblocks = xfs_be64(p + 64) * (XFS_BLOCK_SIZE / 512);
        ip->attr.va_blksize = XFS_BLOCK_SIZE;
        if (type == VCHR || type == VBLK) {
                /* Stock writers pack a 14-bit major above an 18-bit minor. */
                uint32_t dev = xfs_be32(p + XFS_INODE_CORE);

                ip->attr.va_rdev = makedev(dev >> 18, dev & 0x3ffff);
        }
        if (xfs_inode_time(xm, p + 32, &ip->attr.va_atime) != 0 ||
            xfs_inode_time(xm, p + 40, &ip->attr.va_mtime) != 0 ||
            xfs_inode_time(xm, p + 48, &ip->attr.va_ctime) != 0) {
                xfs_free_inode(ip);
                goto out;
        }
        memcpy(ip->fork, p + XFS_INODE_CORE, literal);
        brelse(bp);
        if (ip->afork_size != 0 && (error = xfs_attr_check(ip)) != 0) {
                xfs_free_inode(ip);
                return error;
        }
        *ipp = ip;
        return 0;
out:
        brelse(bp);
        return error;
}

static int
lookup_records(struct xfs_mount *xm, const unsigned char *p, unsigned count,
    uint64_t lbn, struct xfs_extent *ex)
{
        uint64_t end = 0;
        struct xfs_extent first = { 0 };

        for (unsigned i = 0; i < count; i++, p += 16) {
                uint64_t bno;
                struct xfs_extent entry;

                xfs_decode_extent(p, &entry);
                if (entry.count == 0 || entry.start < end ||
                    fsblock(xm, entry.disk, entry.count, &bno) != 0 ||
                    (bno < xm->log_start + xm->log_blocks &&
                    bno + entry.count > xm->log_start))
                        return EIO;
                end = entry.start + entry.count;
                if (first.count == 0 && end > lbn)
                        first = entry;
        }
        *ex = first;
        return 0;
}

/* Return the extent containing lbn, or the first extent after it. */
int
xfs_fork_extent(struct xfs_mount *xm, const struct xfs_fork *fork, uint64_t lbn,
    struct xfs_extent *ex)
{
        const unsigned char *p = fork->p;
        unsigned level, count, capacity;
        struct buf *bp = NULL;
        uint64_t fsb, right;
        int error = 0;

        if (fork->format == XFS_EXTENTS)
                return lookup_records(xm, p, fork->nextents, lbn, ex);
        if (fork->format != XFS_BTREE)
                return EIO;
        level = xfs_be16(p);
        count = xfs_be16(p + 2);
        capacity = (fork->size - 4) / 16;
        p += 4;
        if (level == 0 || level > 8)
                return EIO;
        for (; level != 0; --level) {
                unsigned choice = 0;
                uint64_t previous = 0;

                if (count == 0 || count > capacity) {
                        error = EIO;
                        goto out;
                }
                for (unsigned i = 0; i < count; i++) {
                        uint64_t key = xfs_be64(p + i * 8);

                        if ((i && key <= previous) ||
                            key >= (UINT64_C(1) << 54)) {
                                error = EIO;
                                goto out;
                        }
                        if (key <= lbn)
                                choice = i;
                        previous = key;
                }
                fsb = xfs_be64(p + (capacity + choice) * 8);
                if (bp != NULL)
                        brelse(bp);
                bp = NULL;
                if ((error = xfs_bread(xm, fsb, &bp)) != 0)
                        return error;
                p = bp->b_data;
                if (xfs_be32(p) != XFS_BMAP_MAGIC ||
                    xfs_be16(p + 4) != level - 1) {
                        error = EIO;
                        goto out;
                }
                count = xfs_be16(p + 6);
                right = xfs_be64(p + 16);
                p += 24;
                capacity = (XFS_BLOCK_SIZE - 24) / 16;
        }
        if (count == 0 || count > capacity) {
                error = EIO;
                goto out;
        }
        error = lookup_records(xm, p, count, lbn, ex);
        if (error != 0 || ex->count != 0 || right == UINT64_MAX)
                goto out;

        /* The requested offset is in the gap between two leaves. */
        brelse(bp);
        if ((error = xfs_bread(xm, right, &bp)) != 0)
                return error;
        p = bp->b_data;
        count = xfs_be16(p + 6);
        if (xfs_be32(p) != XFS_BMAP_MAGIC || xfs_be16(p + 4) != 0 ||
            xfs_be64(p + 8) != fsb || count == 0 || count > capacity ||
            ((xfs_be64(p + 24) >> 9) & ((UINT64_C(1) << 54) - 1)) <= lbn)
                error = EIO;
        else
                error = lookup_records(xm, p + 24, count, lbn, ex);
out:
        if (bp != NULL)
                brelse(bp);
        return error;
}

int
xfs_find_extent(struct xfs_inode *ip, uint64_t lbn, struct xfs_extent *ex)
{
        struct xfs_fork fork = {
                ip->fork, ip->nextents, ip->fork_size, ip->format
        };

        return xfs_fork_extent(ip->mount, &fork, lbn, ex);
}
