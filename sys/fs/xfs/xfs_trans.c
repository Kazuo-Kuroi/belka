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
 * inode with its extent list, the AGF, the free-space B+tree blocks it
 * changes and the superblock. Records change in place; a free that would
 * split a block or empty one fails with EOPNOTSUPP before its transaction.
 */
#define AGF_MAGIC 0x58414746u
#define ABTB_MAGIC 0x41425442u
#define ABTC_MAGIC 0x41425443u
#define ALLOC_HEADER 16
#define ALLOC_LEAF_MAX ((XFS_BLOCK_SIZE - ALLOC_HEADER) / 8)
#define ALLOC_NODE_MAX ((XFS_BLOCK_SIZE - ALLOC_HEADER) / 12)
#define ALLOC_PTRS (ALLOC_HEADER + ALLOC_NODE_MAX * 8)
#define ALLOC_MAX_DEPTH 8
#define NULL_AGBLOCK 0xffffffffu
#define TRANS_BLOCKS 16                 /* free-space tree blocks one free may read */
#define DIFLAG_IMMUTABLE 0x0008
#define DIFLAG_APPEND 0x0010

struct trans_buffer {
        uint64_t daddr;                 /* basic blocks */
        uint32_t agb;
        unsigned size, type;
        int dirty;
        unsigned char format[XFS_BUF_FORMAT_BYTES(XFS_BLOCK_SIZE)];
        unsigned char data[XFS_BLOCK_SIZE];
};

/* One free: the inode, the superblock, the AGF and the tree blocks read. */
struct free_trans {
        struct xfs_mount *xm;
        uint64_t base;                  /* the group's first linear block */
        uint32_t length;                /* blocks in the group */
        unsigned used;
        struct trans_buffer sb, agf;
        struct trans_buffer blocks[TRANS_BLOCKS];
        unsigned char format[XFS_LOG_INODE_FORMAT], core[XFS_DINODE_CORE];
        unsigned char disk[XFS_BLOCK_SIZE];     /* the core and literal area */
};

/* A free-space B+tree: by block, or by count then block. */
struct alloc_tree {
        uint32_t root, magic;
        unsigned depth;
        int by_count;
};

/* The blocks and slots from a leaf (level 0) up to the root. */
struct alloc_path {
        struct trans_buffer *block[ALLOC_MAX_DEPTH];
        unsigned slot[ALLOC_MAX_DEPTH];
};

struct alloc_rec {
        uint32_t start, count;
};

static int
load_buffer(struct xfs_mount *xm, struct trans_buffer *b, uint64_t daddr,
    unsigned size, unsigned type)
{
        const unsigned ss = xm->dev->bd_secsize;
        struct buf *bp;
        int error;

        b->daddr = daddr;
        b->size = size;
        b->type = type;
        b->dirty = 0;
        error = bread(xm->dev, daddr * XFS_LOG_BASIC / ss, size, &bp);
        if (error != 0)
                return error;
        memcpy(b->data, bp->b_data, size);
        brelse(bp);
        return 0;
}

/* Write logged images home after their checkpoint. */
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

/* A tree block of the group at level, read once per transaction. */
static int
tree_block(struct free_trans *t, const struct alloc_tree *tree, uint32_t agb,
    unsigned level, struct trans_buffer **out)
{
        const unsigned fs_basic = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        struct trans_buffer *b = NULL;
        unsigned count;
        int error;

        if (agb * (uint64_t)XFS_BLOCK_SIZE < 4u * t->xm->sector_size || agb >= t->length)
                return EIO;
        for (unsigned i = 0; i < t->used && b == NULL; i++)
                if (t->blocks[i].agb == agb)
                        b = &t->blocks[i];
        if (b == NULL) {
                if (t->used == TRANS_BLOCKS)
                        return EOPNOTSUPP;
                b = &t->blocks[t->used];
                error = load_buffer(t->xm, b, (t->base + agb) * fs_basic, XFS_BLOCK_SIZE,
                    XFS_BLFT_BTREE);
                if (error != 0)
                        return error;
                b->agb = agb;
                t->used++;
        }
        count = xfs_be16(b->data + 6);
        /* Only a root leaf may be empty: the group has no free space. */
        if (xfs_be32(b->data) != tree->magic || xfs_be16(b->data + 4) != level ||
            (count == 0 && tree->depth != 1) ||
            count > (level == 0 ? ALLOC_LEAF_MAX : ALLOC_NODE_MAX))
                return EIO;
        *out = b;
        return 0;
}

static struct alloc_rec
tree_rec(const struct trans_buffer *b, unsigned i)
{
        const unsigned char *p = b->data + ALLOC_HEADER + 8 * i;

        return (struct alloc_rec){ xfs_be32(p), xfs_be32(p + 4) };
}

static int
rec_cmp(const struct alloc_tree *tree, struct alloc_rec a, struct alloc_rec b)
{
        if (tree->by_count && a.count != b.count)
                return a.count < b.count ? -1 : 1;
        return a.start < b.start ? -1 : a.start > b.start;
}

/*
 * Descend to the leaf where key belongs. The leaf slot is the first record
 * not below key; *exact says whether that record equals it.
 */
static int
tree_lookup(struct free_trans *t, const struct alloc_tree *tree, struct alloc_rec key,
    struct alloc_path *path, int *exact)
{
        uint32_t agb = tree->root;

        for (unsigned level = tree->depth; level-- > 0;) {
                struct trans_buffer *b;
                unsigned count, slot = 0;
                int error = tree_block(t, tree, agb, level, &b);

                if (error != 0)
                        return error;
                count = xfs_be16(b->data + 6);
                path->block[level] = b;
                if (level == 0) {
                        while (slot < count && rec_cmp(tree, tree_rec(b, slot), key) < 0)
                                slot++;
                        path->slot[0] = slot;
                        *exact = slot < count && rec_cmp(tree, tree_rec(b, slot), key) == 0;
                        return 0;
                }
                while (slot + 1 < count && rec_cmp(tree, tree_rec(b, slot + 1), key) <= 0)
                        slot++;
                path->slot[level] = slot;
                agb = xfs_be32(b->data + ALLOC_PTRS + 4 * slot);
        }
        return EIO;
}

/* Copy each block's first key into its parent, as far up as it changed. */
static void
fix_keys(const struct alloc_tree *tree, struct alloc_path *path)
{
        for (unsigned level = 1; level < tree->depth; level++) {
                const unsigned char *first = path->block[level - 1]->data + ALLOC_HEADER;
                struct trans_buffer *parent = path->block[level];
                unsigned char *key = parent->data + ALLOC_HEADER + 8 * path->slot[level];

                if (memcmp(key, first, 8) == 0)
                        return;
                memcpy(key, first, 8);
                parent->dirty = 1;
                if (path->slot[level] != 0)
                        return;
        }
}

static int
tree_find(struct free_trans *t, const struct alloc_tree *tree, struct alloc_rec rec,
    struct alloc_path *path)
{
        int exact, error = tree_lookup(t, tree, rec, path, &exact);

        return error != 0 ? error : exact ? 0 : EIO;
}

static int
tree_set(struct free_trans *t, const struct alloc_tree *tree, struct alloc_rec old,
    struct alloc_rec rec)
{
        struct alloc_path path;
        int error = tree_find(t, tree, old, &path);
        unsigned char *p;

        if (error != 0)
                return error;
        p = path.block[0]->data + ALLOC_HEADER + 8 * path.slot[0];
        store_be32(p, rec.start);
        store_be32(p + 4, rec.count);
        path.block[0]->dirty = 1;
        fix_keys(tree, &path);
        return 0;
}

static int
tree_delete(struct free_trans *t, const struct alloc_tree *tree, struct alloc_rec rec)
{
        struct alloc_path path;
        int error = tree_find(t, tree, rec, &path);
        unsigned char *leaf;
        unsigned count;

        if (error != 0)
                return error;
        leaf = path.block[0]->data;
        count = xfs_be16(leaf + 6);
        if (count == 1 && tree->depth != 1)
                return EOPNOTSUPP;      /* the leaf would go */
        memmove(leaf + ALLOC_HEADER + 8 * path.slot[0],
            leaf + ALLOC_HEADER + 8 * (path.slot[0] + 1), 8 * (count - path.slot[0] - 1));
        memset(leaf + ALLOC_HEADER + 8 * (count - 1), 0, 8);
        store_be16(leaf + 6, (uint16_t)(count - 1));
        path.block[0]->dirty = 1;
        fix_keys(tree, &path);
        return 0;
}

static int
tree_insert(struct free_trans *t, const struct alloc_tree *tree, struct alloc_rec rec)
{
        struct alloc_path path;
        unsigned char *leaf, *p;
        unsigned count;
        int exact, error = tree_lookup(t, tree, rec, &path, &exact);

        if (error != 0)
                return error;
        if (exact)
                return EIO;
        leaf = path.block[0]->data;
        count = xfs_be16(leaf + 6);
        if (count == ALLOC_LEAF_MAX)
                return EOPNOTSUPP;      /* the leaf would split */
        p = leaf + ALLOC_HEADER + 8 * path.slot[0];
        memmove(p + 8, p, 8 * (count - path.slot[0]));
        store_be32(p, rec.start);
        store_be32(p + 4, rec.count);
        store_be16(leaf + 6, (uint16_t)(count + 1));
        path.block[0]->dirty = 1;
        fix_keys(tree, &path);
        return 0;
}

/* The free extents just before and after block agb in the by-block tree. */
static int
tree_neighbours(struct free_trans *t, const struct alloc_tree *tree, uint32_t agb,
    struct alloc_rec *prev, struct alloc_rec *next, int *has_prev, int *has_next)
{
        struct alloc_path path;
        struct trans_buffer *leaf, *sib;
        unsigned count;
        int exact, error = tree_lookup(t, tree, (struct alloc_rec){ agb, 0 }, &path, &exact);

        if (error != 0)
                return error;
        if (exact)
                return EIO;             /* agb is already free */
        leaf = path.block[0];
        count = xfs_be16(leaf->data + 6);
        *has_prev = *has_next = 0;
        if (path.slot[0] > 0) {
                *prev = tree_rec(leaf, path.slot[0] - 1);
                *has_prev = 1;
        } else if (xfs_be32(leaf->data + 8) != NULL_AGBLOCK) {
                if ((error = tree_block(t, tree, xfs_be32(leaf->data + 8), 0, &sib)) != 0)
                        return error;
                *prev = tree_rec(sib, xfs_be16(sib->data + 6) - 1u);
                *has_prev = 1;
        }
        if (path.slot[0] < count) {
                *next = tree_rec(leaf, path.slot[0]);
                *has_next = 1;
        } else if (xfs_be32(leaf->data + 12) != NULL_AGBLOCK) {
                if ((error = tree_block(t, tree, xfs_be32(leaf->data + 12), 0, &sib)) != 0)
                        return error;
                *next = tree_rec(sib, 0);
                *has_next = 1;
        }
        return 0;
}

/* The longest free extent: the last record of the by-count tree. */
static int
tree_longest(struct free_trans *t, const struct alloc_tree *tree, uint32_t *longest)
{
        uint32_t agb = tree->root;

        for (unsigned level = tree->depth; level-- > 0;) {
                struct trans_buffer *b;
                unsigned last;
                int error = tree_block(t, tree, agb, level, &b);

                if (error != 0)
                        return error;
                last = xfs_be16(b->data + 6) - 1u;
                if (level == 0) {
                        *longest = tree_rec(b, last).count;
                        return 0;
                }
                agb = xfs_be32(b->data + ALLOC_PTRS + 4 * last);
        }
        return EIO;
}

/*
 * Return blocks [agb, agb + length) of group ag to free space, merging with
 * free neighbours, and update the AGF and superblock images. Nothing is
 * written; on failure the transaction is dropped.
 */
static int
free_blocks(struct free_trans *t, uint32_t ag, uint32_t agb, uint32_t length)
{
        struct xfs_mount *xm = t->xm;
        const unsigned fs_basic = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        unsigned char *agf = t->agf.data, *sb = t->sb.data;
        struct alloc_rec prev, next, merged = { agb, length };
        struct alloc_tree bno, cnt;
        uint64_t fdblocks;
        uint32_t longest;
        int has_prev, has_next, left, right, error;

        t->base = (uint64_t)ag * xm->agblocks;
        t->length = (uint32_t)(xm->blocks - t->base < xm->agblocks ?
            xm->blocks - t->base : xm->agblocks);
        t->used = 0;
        if ((error = load_buffer(xm, &t->sb, 0, xm->sector_size, XFS_BLFT_SB)) != 0 ||
            (error = load_buffer(xm, &t->agf, t->base * fs_basic +
                xm->sector_size / XFS_LOG_BASIC, xm->sector_size, XFS_BLFT_AGF)) != 0)
                return error;
        if (xfs_be32(agf) != AGF_MAGIC || xfs_be32(agf + 4) != 1 ||
            xfs_be32(agf + 8) != ag || xfs_be32(agf + 12) != t->length ||
            length == 0 || agb >= t->length || length > t->length - agb)
                return EIO;
        bno = (struct alloc_tree){ xfs_be32(agf + 16), ABTB_MAGIC, xfs_be32(agf + 28), 0 };
        cnt = (struct alloc_tree){ xfs_be32(agf + 20), ABTC_MAGIC, xfs_be32(agf + 32), 1 };
        if (bno.depth == 0 || bno.depth > ALLOC_MAX_DEPTH || cnt.depth == 0 ||
            cnt.depth > ALLOC_MAX_DEPTH)
                return EIO;
        error = tree_neighbours(t, &bno, agb, &prev, &next, &has_prev, &has_next);
        if (error != 0)
                return error;
        if ((has_prev && prev.start + (uint64_t)prev.count > agb) ||
            (has_next && agb + (uint64_t)length > next.start))
                return EIO;
        left = has_prev && prev.start + prev.count == agb;
        right = has_next && agb + length == next.start;
        if (left) {
                merged.start = prev.start;
                merged.count += prev.count;
        }
        if (right)
                merged.count += next.count;

        /* Take the merged neighbours out of the by-count order first. */
        if ((left && (error = tree_delete(t, &cnt, prev)) != 0) ||
            (right && (error = tree_delete(t, &cnt, next)) != 0))
                return error;
        if (left)
                error = tree_set(t, &bno, prev, merged);
        else if (right)
                error = tree_set(t, &bno, next, merged);
        else
                error = tree_insert(t, &bno, merged);
        if (error == 0 && left && right)
                error = tree_delete(t, &bno, next);
        if (error == 0)
                error = tree_insert(t, &cnt, merged);
        if (error == 0)
                error = tree_longest(t, &cnt, &longest);
        if (error != 0)
                return error;
        fdblocks = xfs_be64(sb + 144) + length;
        if (fdblocks > xm->blocks)
                return EIO;
        store_be32(agf + 52, xfs_be32(agf + 52) + length);
        store_be32(agf + 56, longest);
        store_be32(sb + 144, (uint32_t)(fdblocks >> 32));
        store_be32(sb + 148, (uint32_t)fdblocks);
        t->agf.dirty = t->sb.dirty = 1;
        return 0;
}

static int
log_buffer(struct trans_buffer *b, struct xfs_log_vector *vectors, size_t *count,
    size_t *payload)
{
        int bytes;

        if (!b->dirty)
                return 0;
        bytes = xfs_log_encode_full_buffer(b->format, sizeof(b->format), b->daddr,
            b->size / XFS_LOG_BASIC, b->type);
        if (bytes < 0)
                return EINVAL;
        vectors[(*count)++] = (struct xfs_log_vector){ b->format, (size_t)bytes };
        vectors[(*count)++] = (struct xfs_log_vector){ b->data, b->size };
        *payload += 2 * XFS_LOG_OP_SIZE + (size_t)bytes + b->size;
        return 0;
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
        struct xfs_log_vector vectors[3 + 2 * (TRANS_BLOCKS + 2)];
        unsigned char saved[16];
        struct xfs_extent ex;
        uint64_t fsb, nblocks = xfs_be64(disk + 64);
        uint32_t ag, agb, length;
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
        agb = (uint32_t)(fsb & ((UINT64_C(1) << xm->ag_shift) - 1));
        if (ag >= xm->agcount || length > nblocks)
                return EIO;
        if ((error = free_blocks(t, ag, agb, length)) != 0)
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
                error = EINVAL;
                goto undo;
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
        error = log_buffer(&t->sb, vectors, &count, &payload);
        if (error == 0)
                error = log_buffer(&t->agf, vectors, &count, &payload);
        for (unsigned i = 0; i < t->used && error == 0; i++)
                error = log_buffer(&t->blocks[i], vectors, &count, &payload);
        if (error == 0 && payload > xm->log->record_size)
                error = EOPNOTSUPP;
        if (error == 0)
                error = xfs_log_commit(xm, vectors, count);
        if (error != 0) {
                /* Nothing was published: put the inode image back. */
                store_be32(disk + 76, xfs_be32(disk + 76) + (ex.start >= keep));
                store_be32(disk + 64, (uint32_t)(nblocks >> 32));
                store_be32(disk + 68, (uint32_t)nblocks);
                goto undo;
        }
        /* The checkpoint is durable; a failure from here on needs recovery. */
        error = write_home(xm, a->bno * fs_basic, XFS_BLOCK_SIZE, a->offset, disk,
            xm->inode_size);
        if (error == 0)
                error = write_home(xm, t->sb.daddr, t->sb.size, 0, t->sb.data, t->sb.size);
        if (error == 0)
                error = write_home(xm, t->agf.daddr, t->agf.size, 0, t->agf.data, t->agf.size);
        for (unsigned i = 0; i < t->used && error == 0; i++)
                if (t->blocks[i].dirty)
                        error = write_home(xm, t->blocks[i].daddr, t->blocks[i].size, 0,
                            t->blocks[i].data, t->blocks[i].size);
        if (error == 0)
                error = blkdev_flush(xm->dev);
        if (error != 0)
                home_failed(xm, error);
        return error;
undo:
        memcpy(rec, saved, sizeof(saved));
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
        t->xm = xm;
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
                    "freeing them needs a free-space B+tree change not yet written\n",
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
