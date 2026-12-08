/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-07
 * SPDX-License-Identifier: MIT
 */

/*
 * A data fork's extent records under edit in one writer transaction.
 * The fork is an extent list in the inode or a B+tree of one level: a
 * root in the inode whose keys and pointers name leaf blocks of up to
 * LEAF_MAX records each, linked to their siblings. xfs_bmap_load() reads
 * every record into one sorted array, one edit replaces a run of it, and
 * xfs_bmap_plan() lays the array out again: in the inode while it fits,
 * else in leaves. Only the leaves around the edit change. A leaf other
 * than the root's only child keeps at least LEAF_MIN records: one that
 * would fall below takes records from a neighbour or joins it, and one
 * that would overflow splits. The changed leaves are logged as buffer
 * items, the new root as the inode's B+tree root. See doc/design/xfs-v4.md.
 */
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/systm.h>

#include "fs/xfs/xfs.h"

#define BMAP_MAGIC 0x424d4150u
#define BMAP_HEADER 24
#define LEAF_MAX ((XFS_BLOCK_SIZE - BMAP_HEADER) / 16)
#define LEAF_MIN (LEAF_MAX / 2)
#define EXTENT_MAX ((UINT32_C(1) << 21) - 1)
#define OFFSET_LIMIT (UINT64_C(1) << 54)
#define NULLFSB UINT64_MAX

static void
put16(unsigned char *p, uint16_t v)
{
        p[0] = (unsigned char)(v >> 8);
        p[1] = (unsigned char)v;
}

static void
put32(unsigned char *p, uint32_t v)
{
        put16(p, (uint16_t)(v >> 16));
        put16(p + 2, (uint16_t)v);
}

static void
put64(unsigned char *p, uint64_t v)
{
        put32(p, (uint32_t)(v >> 32));
        put32(p + 4, (uint32_t)v);
}

void
xfs_encode_extent(unsigned char *p, const struct xfs_extent *ex)
{
        put64(p, (uint64_t)(ex->unwritten != 0) << 63 | ex->start << 9 | ex->disk >> 43);
        put64(p + 8, (ex->disk & ((UINT64_C(1) << 43) - 1)) << 21 | ex->count);
}

/*
 * Log the 128-byte chunks of a block that differ between old and data:
 * a buffer item, then one region per run of changed chunks.
 */
int
xfs_log_changed_block(unsigned char *format, size_t capacity, uint64_t daddr, unsigned type,
    const unsigned char *old, const unsigned char *data, struct xfs_log_vector *v,
    size_t *count, size_t *payload)
{
        const unsigned chunks = XFS_BLOCK_SIZE / XFS_BUF_CHUNK;
        uint32_t map = 0;
        int bytes;

        for (unsigned i = 0; i < chunks; i++)
                if (memcmp(old + i * XFS_BUF_CHUNK, data + i * XFS_BUF_CHUNK,
                    XFS_BUF_CHUNK) != 0)
                        map |= UINT32_C(1) << i;
        if (map == 0)
                return 0;
        bytes = xfs_log_encode_buffer_chunks(format, capacity, daddr,
            XFS_BLOCK_SIZE / XFS_LOG_BASIC, type, map);
        if (bytes < 0)
                return EINVAL;
        v[(*count)++] = (struct xfs_log_vector){ format, (size_t)bytes };
        *payload += XFS_LOG_OP_SIZE + (size_t)bytes;
        for (unsigned i = 0; i < chunks;) {
                unsigned run = 0;

                while (i + run < chunks && ((map >> (i + run)) & 1) != 0)
                        run++;
                if (run == 0) {
                        i++;
                        continue;
                }
                v[(*count)++] = (struct xfs_log_vector){ data + i * XFS_BUF_CHUNK,
                        run * XFS_BUF_CHUNK };
                *payload += XFS_LOG_OP_SIZE + run * XFS_BUF_CHUNK;
                i += run;
        }
        return 0;
}

static int
new_buf(struct xfs_bmap *b, uint64_t fsb, struct xfs_bmap_buf **bpp)
{
        struct xfs_bmap_buf *bp;
        uint64_t bno;
        int error;

        if (b->nbufs == XFS_BMAP_BUFS)
                return EOPNOTSUPP;
        if ((error = xfs_fsblock(b->xm, fsb, 1, &bno)) != 0)
                return error;
        bp = kmem_zalloc(sizeof(*bp), KM_SLEEP);
        bp->fsb = fsb;
        bp->daddr = bno * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        b->buf[b->nbufs++] = bp;
        *bpp = bp;
        return 0;
}

/* Read leaf fsb into a buffer of the edit, and check its header. */
static int
read_leaf(struct xfs_bmap *b, uint64_t fsb, struct xfs_bmap_buf **bpp)
{
        struct xfs_bmap_buf *bp;
        int error;

        if ((error = new_buf(b, fsb, &bp)) != 0)
                return error;
        if ((error = xfs_read_block(b->xm, fsb, bp->data)) != 0)
                return error;
        memcpy(bp->old, bp->data, XFS_BLOCK_SIZE);
        if (xfs_be32(bp->data) != BMAP_MAGIC || xfs_be16(bp->data + 4) != 0 ||
            xfs_be16(bp->data + 6) == 0 || xfs_be16(bp->data + 6) > LEAF_MAX)
                return EIO;
        *bpp = bp;
        return 0;
}

static int
check_records(const struct xfs_bmap *b)
{
        uint64_t end = 0;

        for (unsigned i = 0; i < b->n; i++) {
                const struct xfs_extent *ex = &b->rec[i];

                if (ex->count == 0 || ex->start < end || ex->start + ex->count > OFFSET_LIMIT)
                        return EIO;
                end = ex->start + ex->count;
        }
        return 0;
}

/*
 * Read the data fork of the inode image disk, whose data fork holds
 * fork_size bytes. A B+tree deeper than one level below the root, or any
 * other format, fails with EOPNOTSUPP. Call xfs_bmap_release() after,
 * whatever this returns.
 */
int
xfs_bmap_load(struct xfs_bmap *b, struct xfs_mount *xm, const unsigned char *disk,
    unsigned fork_size)
{
        const unsigned char *fork = disk + XFS_INODE_CORE;
        const unsigned nextents = xfs_be32(disk + 76);
        uint64_t left = NULLFSB;
        int error = 0;

        memset(b, 0, sizeof(*b));
        b->xm = xm;
        b->fork_size = fork_size;
        b->capacity = fork_size / 16;
        b->slots = fork_size < 20 ? 0 : (fork_size - 4) / 16;
        b->format = disk[5];
        if (b->format != XFS_EXTENTS && b->format != XFS_BTREE)
                return EOPNOTSUPP;
        if ((b->format == XFS_EXTENTS && nextents > b->capacity) ||
            (b->format == XFS_BTREE && (nextents <= b->capacity || b->slots == 0 ||
            nextents > b->slots * LEAF_MAX)))
                return EIO;
        b->max = nextents + 4;
        b->rec = kmem_alloc(b->max * sizeof(*b->rec), KM_SLEEP);
        if (b->slots != 0) {
                b->leaf = kmem_alloc(b->slots * sizeof(*b->leaf), KM_SLEEP);
                b->lcount = kmem_alloc(b->slots * sizeof(*b->lcount), KM_SLEEP);
                b->root = kmem_zalloc(BMAP_HEADER + 16 * b->slots, KM_SLEEP);
        }
        if (b->format == XFS_EXTENTS) {
                for (unsigned i = 0; i < nextents; i++)
                        xfs_decode_extent(fork + 16 * i, &b->rec[i]);
                b->n = nextents;
                return check_records(b);
        }

        if (xfs_be16(fork) != 1)
                return xfs_be16(fork) == 0 || xfs_be16(fork) > 8 ? EIO : EOPNOTSUPP;
        b->nleaves = xfs_be16(fork + 2);
        if (b->nleaves == 0 || b->nleaves > b->slots)
                return EIO;
        for (unsigned i = 0; i < b->nleaves && error == 0; i++) {
                const uint64_t key = xfs_be64(fork + 4 + 8 * i);
                const uint64_t fsb = xfs_be64(fork + 4 + 8 * (b->slots + i));
                const unsigned char *p;
                struct xfs_bmap_buf *bp;
                unsigned count;

                if ((error = read_leaf(b, fsb, &bp)) != 0)
                        break;
                p = bp->data;
                count = xfs_be16(p + 6);
                if (xfs_be64(p + 8) != left ||
                    xfs_be64(p + 16) != (i + 1 < b->nleaves ?
                    xfs_be64(fork + 4 + 8 * (b->slots + i + 1)) : NULLFSB) ||
                    b->n + count > nextents) {
                        error = EIO;
                        break;
                }
                for (unsigned j = 0; j < count; j++)
                        xfs_decode_extent(p + BMAP_HEADER + 16 * j, &b->rec[b->n + j]);
                if (b->rec[b->n].start != key)
                        error = EIO;
                b->leaf[i] = fsb;
                b->lcount[i] = count;
                b->n += count;
                left = fsb;
        }
        /* Only the leaves an edit reaches are kept. */
        for (unsigned i = 0; i < b->nbufs; i++)
                kmem_free(b->buf[i], sizeof(*b->buf[i]));
        b->nbufs = 0;
        if (error == 0 && b->n != nextents)
                error = EIO;
        if (error == 0)
                error = check_records(b);
        return error;
}

void
xfs_bmap_release(struct xfs_bmap *b)
{
        for (unsigned i = 0; i < b->nbufs; i++)
                kmem_free(b->buf[i], sizeof(*b->buf[i]));
        if (b->rec != NULL)
                kmem_free(b->rec, b->max * sizeof(*b->rec));
        if (b->leaf != NULL) {
                kmem_free(b->leaf, b->slots * sizeof(*b->leaf));
                kmem_free(b->lcount, b->slots * sizeof(*b->lcount));
                kmem_free(b->root, BMAP_HEADER + 16 * b->slots);
        }
        memset(b, 0, sizeof(*b));
}

/*
 * Replace records [at, at + removed) with v[0..added). Records that stay
 * the same at either end are left out of the change, so that it reaches
 * as few leaves as it can. One edit per transaction.
 */
static int
splice(struct xfs_bmap *b, unsigned at, unsigned removed, const struct xfs_extent *v,
    unsigned added)
{
        while (removed != 0 && added != 0 && memcmp(&b->rec[at], v, sizeof(*v)) == 0) {
                at++;
                removed--;
                added--;
                v++;
        }
        while (removed != 0 && added != 0 &&
            memcmp(&b->rec[at + removed - 1], &v[added - 1], sizeof(*v)) == 0) {
                removed--;
                added--;
        }
        if (b->changed || b->n - removed + added > b->max)
                return EINVAL;
        memmove(&b->rec[at + added], &b->rec[at + removed],
            (b->n - at - removed) * sizeof(*b->rec));
        memcpy(&b->rec[at], v, added * sizeof(*v));
        b->n = b->n - removed + added;
        b->changed = 1;
        b->at = at;
        b->removed = removed;
        b->added = added;
        return 0;
}

/*
 * Map count blocks from fsb at file block lbn, a hole: the extent before
 * or after grows when the blocks continue it, else a record goes in.
 */
int
xfs_bmap_map(struct xfs_bmap *b, uint64_t lbn, uint64_t fsb, uint32_t count)
{
        struct xfs_extent v = { lbn, fsb, count, 0 };
        const struct xfs_extent *prev, *next;
        unsigned i = 0;
        int left, right;

        while (i < b->n && b->rec[i].start <= lbn) {
                if (b->rec[i].start + b->rec[i].count > lbn)
                        return EIO;     /* not a hole */
                i++;
        }
        if (i < b->n && b->rec[i].start < lbn + count)
                return EIO;
        prev = i > 0 ? &b->rec[i - 1] : NULL;
        next = i < b->n ? &b->rec[i] : NULL;
        left = prev != NULL && !prev->unwritten && prev->start + prev->count == lbn &&
            prev->disk + prev->count == fsb && prev->count + count <= EXTENT_MAX;
        right = next != NULL && !next->unwritten && next->start == lbn + count &&
            next->disk == fsb + count && next->count + count <= EXTENT_MAX;
        if (left && right && prev->count + count + next->count <= EXTENT_MAX) {
                v = *prev;
                v.count += count + next->count;
                return splice(b, i - 1, 2, &v, 1);
        }
        if (left) {
                v = *prev;
                v.count += count;
                return splice(b, i - 1, 1, &v, 1);
        }
        if (right) {
                v.count += next->count;
                return splice(b, i, 1, &v, 1);
        }
        return splice(b, i, 0, &v, 1);
}

/*
 * Mark count blocks at file block lbn written. They lie inside one
 * unwritten extent, which splits into up to three records; neighbours of
 * the same state that continue each other then merge.
 */
int
xfs_bmap_convert(struct xfs_bmap *b, uint64_t lbn, uint32_t count)
{
        struct xfs_extent v[5], ex;
        unsigned k = 0, lo, hi, m = 0, j = 0;

        while (k < b->n && b->rec[k].start + b->rec[k].count <= lbn)
                k++;
        if (k == b->n)
                return EIO;
        ex = b->rec[k];
        if (ex.start > lbn || !ex.unwritten || lbn + count > ex.start + ex.count)
                return EIO;
        lo = k > 0 ? k - 1 : k;
        hi = k + 1 < b->n ? k + 2 : k + 1;
        if (lo < k)
                v[m++] = b->rec[lo];
        if (lbn > ex.start)
                v[m++] = (struct xfs_extent){ ex.start, ex.disk, (uint32_t)(lbn - ex.start), 1 };
        v[m++] = (struct xfs_extent){ lbn, ex.disk + (lbn - ex.start), count, 0 };
        if (lbn + count < ex.start + ex.count)
                v[m++] = (struct xfs_extent){ lbn + count, ex.disk + (lbn + count - ex.start),
                        (uint32_t)(ex.start + ex.count - lbn - count), 1 };
        if (hi > k + 1)
                v[m++] = b->rec[k + 1];
        for (unsigned i = 1; i < m; i++) {
                struct xfs_extent *p = &v[j];

                if (p->unwritten == v[i].unwritten && p->start + p->count == v[i].start &&
                    p->disk + p->count == v[i].disk && p->count + v[i].count <= EXTENT_MAX)
                        p->count += v[i].count;
                else
                        v[++j] = v[i];
        }
        return splice(b, lo, hi - lo, v, j + 1);
}

/*
 * Take the last extent off past file block keep, or its part past keep:
 * the blocks to free are *fsb and on, *length of them.
 */
int
xfs_bmap_trim(struct xfs_bmap *b, uint64_t keep, uint64_t *fsb, uint32_t *length)
{
        struct xfs_extent ex;

        if (b->n == 0)
                return EIO;
        ex = b->rec[b->n - 1];
        if (ex.start + ex.count <= keep)
                return EIO;
        if (ex.start >= keep) {
                *fsb = ex.disk;
                *length = ex.count;
                return splice(b, b->n - 1, 1, NULL, 0);
        }
        *fsb = ex.disk + (keep - ex.start);
        *length = (uint32_t)(ex.start + ex.count - keep);
        ex.count = (uint32_t)(keep - ex.start);
        return splice(b, b->n - 1, 1, &ex, 1);
}

/* The group that transaction t changes, beginning it in group ag if none. */
static int
group(struct xfs_bmap *b, struct xfs_alloc_trans *t, int *begun, uint32_t ag)
{
        struct xfs_mount *xm = b->xm;
        int error;

        if (*begun)
                return (uint32_t)(t->base / xm->agblocks) == ag ? 0 : EOPNOTSUPP;
        if ((error = xfs_alloc_begin(t, xm, ag)) != 0)
                return error;
        *begun = 1;
        return 0;
}

/*
 * A new leaf block, near block near when the group allows. Its blocks
 * come from the transaction's group, which is near's when none is begun.
 */
static int
alloc_leaf(struct xfs_bmap *b, struct xfs_alloc_trans *t, int *begun, uint64_t near,
    struct xfs_bmap_buf **bpp)
{
        struct xfs_mount *xm = b->xm;
        const uint32_t agmask = (uint32_t)((UINT64_C(1) << xm->ag_shift) - 1);
        const uint32_t nearag = (uint32_t)(near >> xm->ag_shift);
        uint32_t ag, agb, got;
        int error;

        if (!*begun && (error = group(b, t, begun, nearag)) != 0)
                return error;
        ag = (uint32_t)(t->base / xm->agblocks);
        error = xfs_alloc_alloc(t, ag == nearag ? (uint32_t)near & agmask : UINT32_MAX, 1, 1,
            &agb, &got);
        if (error != 0)
                return error;
        if ((error = new_buf(b, (uint64_t)ag << xm->ag_shift | agb, bpp)) != 0)
                return error;
        (*bpp)->fresh = 1;
        return 0;
}

static int
free_leaf(struct xfs_bmap *b, struct xfs_alloc_trans *t, int *begun, struct xfs_bmap_buf *bp)
{
        struct xfs_mount *xm = b->xm;
        int error = group(b, t, begun, (uint32_t)(bp->fsb >> xm->ag_shift));

        if (error == 0)
                error = xfs_alloc_free(t, (uint32_t)(bp->fsb &
                    ((UINT64_C(1) << xm->ag_shift) - 1)), 1);
        if (error == 0)
                bp->freed = 1;
        return error;
}

/* Lay records [first, first + count) out in leaf bp between its siblings. */
static void
fill_leaf(struct xfs_bmap *b, struct xfs_bmap_buf *bp, unsigned first, unsigned count,
    uint64_t left, uint64_t right)
{
        unsigned char *p = bp->data;
        const unsigned was = bp->fresh ? 0 : xfs_be16(p + 6);

        put32(p, BMAP_MAGIC);
        put16(p + 4, 0);
        put16(p + 6, (uint16_t)count);
        put64(p + 8, left);
        put64(p + 16, right);
        for (unsigned i = 0; i < count; i++)
                xfs_encode_extent(p + BMAP_HEADER + 16 * i, &b->rec[first + i]);
        if (was > count)
                memset(p + BMAP_HEADER + 16 * count, 0, 16 * (was - count));
}

/* Write the root into the inode's fork and in long form for the log. */
static void
write_root(struct xfs_bmap *b, unsigned char *fork)
{
        unsigned char *r = b->root;
        unsigned first = 0;

        memset(fork, 0, b->fork_size);
        put16(fork, 1);
        put16(fork + 2, (uint16_t)b->nleaves);
        memset(r, 0, BMAP_HEADER + 16 * b->slots);
        put32(r, BMAP_MAGIC);
        put16(r + 4, 1);
        put16(r + 6, (uint16_t)b->nleaves);
        put64(r + 8, NULLFSB);
        put64(r + 16, NULLFSB);
        for (unsigned i = 0; i < b->nleaves; i++) {
                put64(fork + 4 + 8 * i, b->rec[first].start);
                put64(fork + 4 + 8 * (b->slots + i), b->leaf[i]);
                put64(r + BMAP_HEADER + 8 * i, b->rec[first].start);
                put64(r + BMAP_HEADER + 8 * (b->nleaves + i), b->leaf[i]);
                first += b->lcount[i];
        }
        b->root_bytes = BMAP_HEADER + 16 * b->nleaves;
}

/*
 * Re-lay the leaves the edit reached: the window of leaves a..z holds m
 * records after it, which go evenly into as few leaves as hold them. The
 * window widens by a neighbour while it holds too few records for one
 * leaf that is not the only one.
 */
static int
relayout(struct xfs_bmap *b, struct xfs_alloc_trans *t, int *begun, int64_t *delta)
{
        struct xfs_bmap_buf *win[3 + 1], *bp;
        unsigned a, z, lo = 0, m, need, have, pos, at = b->at;
        unsigned n_old = b->n - b->added + b->removed;
        uint64_t left, right;
        int error;

        /* The leaves holding the changed records, in the old numbering. */
        if (b->removed == 0)
                at = at > 0 ? at - 1 : 0;
        for (a = 0; a + 1 < b->nleaves && lo + b->lcount[a] <= at; a++)
                lo += b->lcount[a];
        pos = lo;
        z = a;
        if (b->removed != 0)
                while (z + 1 < b->nleaves && pos + b->lcount[z] < b->at + b->removed)
                        pos += b->lcount[z++];
        m = pos + b->lcount[z] - lo;
        if (m + b->added < b->removed || pos + b->lcount[z] > n_old)
                return EIO;
        m = m + b->added - b->removed;
        while (m < LEAF_MIN && (a > 0 || z + 1 < b->nleaves)) {
                if (z + 1 < b->nleaves) {
                        m += b->lcount[++z];
                } else {
                        lo -= b->lcount[--a];
                        m += b->lcount[a];
                }
        }
        have = z - a + 1;
        need = (m + LEAF_MAX - 1) / LEAF_MAX;
        if (need == 0 || need > have + 1)
                return EIO;
        if (have > 3)
                return EOPNOTSUPP;
        if (b->nleaves - have + need > b->slots)
                return EOPNOTSUPP;
        left = a > 0 ? b->leaf[a - 1] : NULLFSB;
        right = z + 1 < b->nleaves ? b->leaf[z + 1] : NULLFSB;

        for (unsigned i = 0; i < have; i++)
                if ((error = read_leaf(b, b->leaf[a + i], &win[i])) != 0)
                        return error;
        for (unsigned i = need; i < have; i++)
                if ((error = free_leaf(b, t, begun, win[i])) != 0)
                        return error;
        if (need > have) {
                if ((error = alloc_leaf(b, t, begun, b->leaf[z], &win[have])) != 0)
                        return error;
        }
        *delta = (int64_t)need - (int64_t)have;

        /* The leaf after the window points back at the window's last. */
        if (right != NULLFSB && win[need - 1]->fsb != b->leaf[z]) {
                if ((error = read_leaf(b, right, &bp)) != 0)
                        return error;
                put64(bp->data + 8, win[need - 1]->fsb);
        }
        for (unsigned i = 0, first = lo; i < need; i++) {
                unsigned count = m / need + (i < m % need);

                fill_leaf(b, win[i], first, count, i == 0 ? left : win[i - 1]->fsb,
                    i + 1 < need ? win[i + 1]->fsb : right);
                first += count;
        }

        /* The root's list of leaves follows. */
        memmove(&b->leaf[a + need], &b->leaf[z + 1], (b->nleaves - z - 1) * sizeof(*b->leaf));
        memmove(&b->lcount[a + need], &b->lcount[z + 1],
            (b->nleaves - z - 1) * sizeof(*b->lcount));
        for (unsigned i = 0; i < need; i++) {
                b->leaf[a + i] = win[i]->fsb;
                b->lcount[a + i] = m / need + (i < m % need);
        }
        b->nleaves = b->nleaves - have + need;
        return 0;
}

/*
 * Lay the edited records out in the inode image disk: its fork, format,
 * extent count and block count. Leaf blocks come from and go back to the
 * group of free-space transaction t, which *begun says is begun; when it
 * is not, it begins in the group of the first block freed, or of near
 * for the first block allocated. A change that needs blocks of another
 * group, or a second level of the tree, fails with EOPNOTSUPP.
 */
int
xfs_bmap_plan(struct xfs_bmap *b, unsigned char *disk, struct xfs_alloc_trans *t,
    int *begun, uint64_t near)
{
        unsigned char *fork = disk + XFS_INODE_CORE;
        int64_t delta = 0;
        uint64_t nblocks;
        int error = 0;

        if (b->n <= b->capacity) {
                /* Records that fit the inode go back into it. */
                for (unsigned i = 0; b->format == XFS_BTREE && i < b->nleaves; i++) {
                        struct xfs_bmap_buf *bp;

                        if ((error = read_leaf(b, b->leaf[i], &bp)) != 0 ||
                            (error = free_leaf(b, t, begun, bp)) != 0)
                                return error;
                        delta--;
                }
                b->nleaves = 0;
                b->format = XFS_EXTENTS;
                memset(fork, 0, b->fork_size);
                for (unsigned i = 0; i < b->n; i++)
                        xfs_encode_extent(fork + 16 * i, &b->rec[i]);
        } else if (b->format == XFS_EXTENTS) {
                struct xfs_bmap_buf *bp;

                /* The list outgrew the inode: one leaf takes it all. */
                if (b->n > LEAF_MAX || b->slots == 0)
                        return EOPNOTSUPP;
                if ((error = alloc_leaf(b, t, begun, near, &bp)) != 0)
                        return error;
                fill_leaf(b, bp, 0, b->n, NULLFSB, NULLFSB);
                b->nleaves = 1;
                b->leaf[0] = bp->fsb;
                b->lcount[0] = b->n;
                b->format = XFS_BTREE;
                delta = 1;
                write_root(b, fork);
        } else {
                if (b->changed && (error = relayout(b, t, begun, &delta)) != 0)
                        return error;
                write_root(b, fork);
        }
        disk[5] = b->format;
        put32(disk + 76, b->n);
        nblocks = xfs_be64(disk + 64) + (uint64_t)delta;
        put64(disk + 64, nblocks);
        return 0;
}

/*
 * Log the leaves the plan changed: a new leaf whole, a freed one as a
 * cancel item, and the changed chunks of the rest.
 */
int
xfs_bmap_log(struct xfs_bmap *b, struct xfs_log_vector *v, size_t *count, size_t *payload)
{
        const unsigned fs_basic = XFS_BLOCK_SIZE / XFS_LOG_BASIC;

        for (unsigned i = 0; i < b->nbufs; i++) {
                struct xfs_bmap_buf *bp = b->buf[i];
                int bytes;

                if (bp->freed) {
                        bytes = xfs_log_encode_cancel_buffer(bp->format, sizeof(bp->format),
                            bp->daddr, fs_basic);
                        if (bytes < 0)
                                return EINVAL;
                        v[(*count)++] = (struct xfs_log_vector){ bp->format, (size_t)bytes };
                        *payload += XFS_LOG_OP_SIZE + (size_t)bytes;
                } else if (bp->fresh) {
                        bytes = xfs_log_encode_full_buffer(bp->format, sizeof(bp->format),
                            bp->daddr, fs_basic, XFS_BLFT_BTREE);
                        if (bytes < 0)
                                return EINVAL;
                        v[(*count)++] = (struct xfs_log_vector){ bp->format, (size_t)bytes };
                        v[(*count)++] = (struct xfs_log_vector){ bp->data, XFS_BLOCK_SIZE };
                        *payload += 2 * XFS_LOG_OP_SIZE + (size_t)bytes + XFS_BLOCK_SIZE;
                } else {
                        int error = xfs_log_changed_block(bp->format, sizeof(bp->format),
                            bp->daddr, XFS_BLFT_BTREE, bp->old, bp->data, v, count, payload);

                        if (error != 0)
                                return error;
                }
        }
        return 0;
}

/* Write the changed leaves home once their checkpoint is durable. */
int
xfs_bmap_write_home(struct xfs_bmap *b)
{
        int error = 0;

        for (unsigned i = 0; i < b->nbufs && error == 0; i++) {
                struct xfs_bmap_buf *bp = b->buf[i];

                if (bp->freed || (!bp->fresh && memcmp(bp->old, bp->data, XFS_BLOCK_SIZE) == 0))
                        continue;
                error = xfs_write_block(b->xm, bp->fsb, bp->data);
        }
        return error;
}
