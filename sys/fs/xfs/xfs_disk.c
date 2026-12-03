/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* Stock V4 geometry, inodes and mappings. See doc/design/xfs-v4.md. */
#include <sys/blkdev.h>
#include <sys/buf.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/stat.h>
#include <sys/systm.h>

#include "fs/xfs/xfs.h"

#define XFS_SB_MAGIC    0x58465342
#define XFS_AGI_MAGIC   0x58414749
#define XFS_IBT_MAGIC   0x49414254
#define XFS_BMAP_MAGIC  0x424d4150

/* Old superblock feature words, limited to features this reader understands. */
#define XFS_V4_ATTR     0x0010
#define XFS_V4_NLINK    0x0020
#define XFS_V4_ALIGN    0x0080
#define XFS_V4_DALIGN   0x0100
#define XFS_V4_LOGV2    0x0400
#define XFS_V4_SECTOR   0x0800
#define XFS_V4_EXTFLAGS 0x1000
#define XFS_V4_DIRV2    0x2000
#define XFS_V4_MOREBITS 0x8000
#define XFS_V4_MASK     (XFS_V4_ATTR | XFS_V4_NLINK | XFS_V4_ALIGN | \
        XFS_V4_DALIGN | XFS_V4_LOGV2 | XFS_V4_SECTOR | XFS_V4_EXTFLAGS | \
        XFS_V4_DIRV2 | XFS_V4_MOREBITS)
#define XFS_V4_F2_MASK  0x028au
#define XFS_V4_FTYPE    0x0200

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

static int
read_ag_block(struct xfs_mount *xm, uint64_t fsb, struct buf **bp)
{
        uint64_t bno;
        int error = fsblock(xm, fsb, 1, &bno);

        if (error != 0)
                return error;
        return bread(xm->dev, bno * (XFS_BLOCK_SIZE / xm->dev->bd_secsize),
            XFS_BLOCK_SIZE, bp);
}

int
xfs_read_block(struct xfs_mount *xm, uint64_t fsb, void *dst)
{
        uint64_t bno;
        uint32_t sectors = XFS_BLOCK_SIZE / xm->dev->bd_secsize;
        int error = fsblock(xm, fsb, 1, &bno);

        if (error != 0)
                return error;
        return blkdev_read(xm->dev, bno * sectors, dst, sectors);
}

int
xfs_super(struct xfs_mount *xm)
{
        struct blkdev *dev = xm->dev;
        struct buf *bp;
        const unsigned char *p;
        unsigned version;
        uint32_t features;
        uint64_t log_block;
        int error;

        if (dev->bd_secsize != 512 && dev->bd_secsize != 4096)
                return EOPNOTSUPP;
        if ((error = bread(dev, 0, dev->bd_secsize, &bp)) != 0)
                return error;
        p = bp->b_data;
        error = EINVAL;
        if (xfs_be32(p) != XFS_SB_MAGIC)
                goto out;
        version = xfs_be16(p + 100);
        if ((version & 15) == 5) {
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
        if (error == 0)
                xm->log_start = log_block;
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
                unsigned count, max, choice = 0;
                uint32_t previous = 0;

                if (block == 0 || block >= maxblock)
                        return EIO;
                if ((error = read_ag_block(xm, base | block, &bp)) != 0)
                        return error;
                p = bp->b_data;
                count = xfs_be16(p + 6);
                max = (XFS_BLOCK_SIZE - 16) / (depth == 0 ? 16 : 8);
                if (xfs_be32(p) != XFS_IBT_MAGIC ||
                    xfs_be16(p + 4) != depth || count == 0 || count > max) {
                        brelse(bp);
                        return EIO;
                }
                for (unsigned i = 0; i < count; i++) {
                        const unsigned char *r = p + 16 + i * (depth ? 4 : 16);
                        uint32_t key = xfs_be32(r);

                        if ((i && key <= previous) ||
                            (key >> xm->inop_shift) >= maxblock) {
                                brelse(bp);
                                return EIO;
                        }
                        previous = key;
                        if (key <= agino)
                                choice = i + 1;
                }
                if (choice == 0) {
                        brelse(bp);
                        return EIO;
                }
                --choice;
                if (depth == 0) {
                        const unsigned char *r = p + 16 + choice * 16;
                        uint32_t slot = agino - xfs_be32(r);

                        error = slot < 64 &&
                            !(xfs_be64(r + 8) & (UINT64_C(1) << slot)) ? 0 : EIO;
                } else {
                        block = xfs_be32(p + 16 + (max + choice) * 4);
                }
                brelse(bp);
        }
        return error;
}

static int
inode_time(const unsigned char *p, struct timespec *ts)
{
        uint32_t sec = xfs_be32(p);

        ts->tv_sec = sec <= INT32_MAX ? (int64_t)sec :
            (int64_t)sec - (INT64_C(1) << 32);
        ts->tv_nsec = xfs_be32(p + 4);
        return ts->tv_nsec < 1000000000 ? 0 : EIO;
}

void
xfs_free_inode(struct xfs_inode *ip)
{
        kmem_free(ip, sizeof(*ip) + ip->fork_size);
}

int
xfs_read_inode(struct xfs_mount *xm, uint64_t ino, struct xfs_inode **ipp)
{
        unsigned ashift = xm->ag_shift + xm->inop_shift;
        uint64_t ag = ino >> ashift;
        uint64_t agino = ino & ((UINT64_C(1) << ashift) - 1);
        unsigned offset = (ino & ((1u << xm->inop_shift) - 1)) * xm->inode_size;
        struct xfs_inode *ip;
        struct buf *bp;
        const unsigned char *p;
        unsigned fork_size, format;
        mode_t mode;
        enum vtype type;
        int error;

        if (ino == 0 || ag >= xm->agcount || agino > UINT32_MAX)
                return EIO;
        if ((error = inode_allocated(xm, ag, (uint32_t)agino)) != 0)
                return error;
        if ((error = read_ag_block(xm, ino >> xm->inop_shift, &bp)) != 0)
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
        fork_size = xm->inode_size - XFS_INODE_CORE;
        if (p[82] != 0) {
                unsigned split = (unsigned)p[82] * 8;

                if (split >= fork_size)
                        goto out;
                /* An empty extent-form attribute fork reserves space
                 * without carrying attributes or access control data. */
                if (p[83] != XFS_EXTENTS || xfs_be16(p + 80) != 0) {
                        error = EOPNOTSUPP;
                        goto out;
                }
                fork_size = split;
        } else if (xfs_be16(p + 80) != 0) {
                goto out;
        }
        switch (mode & S_IFMT) {
        case S_IFDIR: type = VDIR; break;
        case S_IFLNK: type = VLNK; break;
        case S_IFREG: type = VREG; break;
        default: error = EOPNOTSUPP; goto out;
        }
        if (format == XFS_LOCAL) {
                if (type == VREG || xfs_be64(p + 56) > fork_size ||
                    xfs_be32(p + 76) != 0)
                        goto out;
        } else if (format == XFS_EXTENTS) {
                if (xfs_be32(p + 76) > fork_size / 16)
                        goto out;
        } else if (format != XFS_BTREE || xfs_be32(p + 76) == 0) {
                goto out;
        }
        ip = kmem_zalloc(sizeof(*ip) + fork_size, KM_SLEEP);
        ip->mount = xm;
        ip->fork_size = (uint16_t)fork_size;
        ip->format = (uint8_t)format;
        ip->nextents = xfs_be32(p + 76);
        ip->attr.va_type = type;
        ip->attr.va_mode = mode & 07777;
        ip->attr.va_uid = xfs_be32(p + 8);
        ip->attr.va_gid = xfs_be32(p + 12);
        ip->attr.va_nlink = xfs_be32(p + 16);
        ip->attr.va_nodeid = ino;
        ip->attr.va_size = (off_t)xfs_be64(p + 56);
        ip->attr.va_nblocks = xfs_be64(p + 64) * (XFS_BLOCK_SIZE / 512);
        ip->attr.va_blksize = XFS_BLOCK_SIZE;
        if (inode_time(p + 32, &ip->attr.va_atime) != 0 ||
            inode_time(p + 40, &ip->attr.va_mtime) != 0 ||
            inode_time(p + 48, &ip->attr.va_ctime) != 0) {
                xfs_free_inode(ip);
                goto out;
        }
        memcpy(ip->fork, p + XFS_INODE_CORE, fork_size);
        *ipp = ip;
        error = 0;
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
                uint64_t hi = xfs_be64(p), lo = xfs_be64(p + 8), bno;
                struct xfs_extent entry;

                entry.unwritten = (int)(hi >> 63);
                entry.start = (hi >> 9) & ((UINT64_C(1) << 54) - 1);
                entry.disk = ((hi & 511) << 43) | (lo >> 21);
                entry.count = (uint32_t)(lo & ((1u << 21) - 1));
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
xfs_find_extent(struct xfs_inode *ip, uint64_t lbn, struct xfs_extent *ex)
{
        const unsigned char *p = ip->fork;
        unsigned level, count, capacity;
        struct buf *bp = NULL;
        uint64_t fsb, right;
        int error = 0;

        if (ip->format == XFS_EXTENTS)
                return lookup_records(ip->mount, p, ip->nextents, lbn, ex);
        if (ip->format != XFS_BTREE)
                return EIO;
        level = xfs_be16(p);
        count = xfs_be16(p + 2);
        capacity = (ip->fork_size - 4) / 16;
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
                if ((error = read_ag_block(ip->mount, fsb, &bp)) != 0)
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
        error = lookup_records(ip->mount, p, count, lbn, ex);
        if (error != 0 || ex->count != 0 || right == UINT64_MAX)
                goto out;

        /* The requested offset is in the gap between two leaves. */
        brelse(bp);
        if ((error = read_ag_block(ip->mount, right, &bp)) != 0)
                return error;
        p = bp->b_data;
        count = xfs_be16(p + 6);
        if (xfs_be32(p) != XFS_BMAP_MAGIC || xfs_be16(p + 4) != 0 ||
            xfs_be64(p + 8) != fsb || count == 0 || count > capacity ||
            ((xfs_be64(p + 24) >> 9) & ((UINT64_C(1) << 54) - 1)) <= lbn)
                error = EIO;
        else
                error = lookup_records(ip->mount, p + 24, count, lbn, ex);
out:
        if (bp != NULL)
                brelse(bp);
        return error;
}
