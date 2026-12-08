/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-07
 * SPDX-License-Identifier: MIT
 */

/*
 * The free-space B+trees of one allocation group, changed inside one
 * writer transaction. Blocks are read once into the transaction, edited
 * there, and logged as buffer items of the 128-byte chunks that changed;
 * nothing reaches the disk until the transaction commits.
 *
 * Both trees are short-form B+trees of 4 KiB blocks. The by-block tree
 * orders free extents by start and the by-count tree by length, then
 * start. A node's key for a child is the child's first record. Every
 * block other than the root holds at least half its maximum.
 *
 * New tree blocks come from the AGFL, the group's small reserve of free
 * blocks, and emptied ones go back to it. Before a change the AGFL is
 * refilled from the longest free extent so that it holds a block for
 * every level of both trees, and one more for a new root of each. The
 * AGF counts AGFL and tree blocks apart from free extents, so moving a
 * block between them leaves the volume's free count alone.
 */
#include <sys/blkdev.h>
#include <sys/buf.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/systm.h>

#include "fs/xfs/xfs.h"

#define AGF_MAGIC       0x58414746u
#define ABTB_MAGIC      0x41425442u
#define ABTC_MAGIC      0x41425443u
#define HEADER          16
#define LEAF_MAX        ((XFS_BLOCK_SIZE - HEADER) / 8)
#define NODE_MAX        ((XFS_BLOCK_SIZE - HEADER) / 12)
#define PTRS            (HEADER + NODE_MAX * 8)
#define NULL_AGBLOCK    0xffffffffu
#define MAX_DEPTH       8

/* AGF fields */
#define AGF_ROOTS       16
#define AGF_LEVELS      28
#define AGF_FLFIRST     40
#define AGF_FLLAST      44
#define AGF_FLCOUNT     48
#define AGF_FREEBLKS    52
#define AGF_LONGEST     56
#define AGF_BTREEBLKS   60

struct tree {
        struct xfs_alloc_trans *t;
        unsigned which;                 /* 0 by block, 1 by count */
        uint32_t magic;
};

/* Blocks and slots from a leaf (level 0) up to the root. */
struct path {
        struct xfs_alloc_buf *block[MAX_DEPTH];
        unsigned slot[MAX_DEPTH];
};

static void
store_be16(unsigned char *p, uint16_t v)
{
        p[0] = (unsigned char)(v >> 8);
        p[1] = (unsigned char)v;
}

static void
store_be32(unsigned char *p, uint32_t v)
{
        store_be16(p, (uint16_t)(v >> 16));
        store_be16(p + 2, (uint16_t)v);
}

/* Mark bytes [offset, offset + length) of a buffer as changed. */
static void
touch(struct xfs_alloc_buf *b, unsigned offset, unsigned length)
{
        for (unsigned c = offset / XFS_BUF_CHUNK; c * XFS_BUF_CHUNK < offset + length; c++)
                b->dirty |= UINT32_C(1) << c;
}

static void
set_field(struct xfs_alloc_buf *b, unsigned offset, uint32_t value)
{
        store_be32(b->data + offset, value);
        touch(b, offset, 4);
}

static int
load(struct xfs_mount *xm, struct xfs_alloc_buf *b, uint64_t daddr, unsigned size,
    unsigned type)
{
        const unsigned ss = xm->dev->bd_secsize;
        struct buf *bp;
        int error;

        b->daddr = daddr;
        b->size = size;
        b->type = type;
        b->dirty = 0;
        b->agb = NULL_AGBLOCK;
        error = bread(xm->dev, daddr * XFS_LOG_BASIC / ss, size, &bp);
        if (error != 0)
                return error;
        memcpy(b->data, bp->b_data, size);
        brelse(bp);
        return 0;
}

static uint32_t
agf_get(const struct xfs_alloc_trans *t, unsigned offset)
{
        return xfs_be32(t->agf.data + offset);
}

static unsigned
depth(const struct tree *tr)
{
        return agf_get(tr->t, AGF_LEVELS + 4 * tr->which);
}

static unsigned
nrecs(const struct xfs_alloc_buf *b)
{
        return xfs_be16(b->data + 6);
}

static void
set_nrecs(struct xfs_alloc_buf *b, unsigned n)
{
        store_be16(b->data + 6, (uint16_t)n);
        touch(b, 6, 2);
}

static unsigned char *
entry(struct xfs_alloc_buf *b, unsigned i)
{
        return b->data + HEADER + 8 * i;
}

static unsigned char *
pointer(struct xfs_alloc_buf *b, unsigned i)
{
        return b->data + PTRS + 4 * i;
}

static unsigned
max_entries(unsigned level)
{
        return level == 0 ? LEAF_MAX : NODE_MAX;
}

static struct xfs_alloc_rec
entry_rec(struct xfs_alloc_buf *b, unsigned i)
{
        const unsigned char *p = entry(b, i);

        return (struct xfs_alloc_rec){ xfs_be32(p), xfs_be32(p + 4) };
}

static int
compare(const struct tree *tr, struct xfs_alloc_rec a, struct xfs_alloc_rec b)
{
        if (tr->which == 1 && a.count != b.count)
                return a.count < b.count ? -1 : 1;
        return a.start < b.start ? -1 : a.start > b.start;
}

static int
valid_agb(const struct xfs_alloc_trans *t, uint32_t agb)
{
        return agb * (uint64_t)XFS_BLOCK_SIZE >= 4u * t->xm->sector_size &&
            agb < t->length;
}

static struct xfs_alloc_buf *
cached(struct xfs_alloc_trans *t, uint32_t agb)
{
        for (unsigned i = 0; i < t->used; i++)
                if (t->blocks[i].agb == agb)
                        return &t->blocks[i];
        return NULL;
}

/* A tree block at level, read once per transaction and checked. */
static int
get_block(const struct tree *tr, uint32_t agb, unsigned level, struct xfs_alloc_buf **out)
{
        struct xfs_alloc_trans *t = tr->t;
        struct xfs_alloc_buf *b = cached(t, agb);
        unsigned n;
        int error;

        if (!valid_agb(t, agb))
                return EIO;
        if (b == NULL) {
                if (t->used == XFS_ALLOC_BLOCKS)
                        return EOPNOTSUPP;
                b = &t->blocks[t->used];
                error = load(t->xm, b, (t->base + agb) * (XFS_BLOCK_SIZE / XFS_LOG_BASIC),
                    XFS_BLOCK_SIZE, XFS_BLFT_BTREE);
                if (error != 0)
                        return error;
                b->agb = agb;
                t->used++;
        }
        n = nrecs(b);
        /* Only a root leaf may be empty: the group has no free space. */
        if (xfs_be32(b->data) != tr->magic || xfs_be16(b->data + 4) != level ||
            n > max_entries(level) || (n == 0 && !(level == 0 && depth(tr) == 1)))
                return EIO;
        *out = b;
        return 0;
}

/* Take a block from the AGFL for a tree. */
static int
agfl_take(struct xfs_alloc_trans *t, uint32_t *agb)
{
        uint32_t first = agf_get(t, AGF_FLFIRST), count = agf_get(t, AGF_FLCOUNT);

        if (count == 0)
                return EOPNOTSUPP;
        *agb = xfs_be32(t->agfl.data + 4 * first);
        if (!valid_agb(t, *agb))
                return EIO;
        set_field(&t->agf, AGF_FLFIRST, (first + 1) % t->slots);
        set_field(&t->agf, AGF_FLCOUNT, count - 1);
        return 0;
}

/* Put a block on the AGFL. */
static int
agfl_put(struct xfs_alloc_trans *t, uint32_t agb)
{
        uint32_t last = agf_get(t, AGF_FLLAST), count = agf_get(t, AGF_FLCOUNT);

        if (count == t->slots)
                return EOPNOTSUPP;
        last = (last + 1) % t->slots;
        set_field(&t->agfl, 4 * last, agb);
        set_field(&t->agf, AGF_FLLAST, last);
        set_field(&t->agf, AGF_FLCOUNT, count + 1);
        return 0;
}

/* A new, empty tree block at level, taken from the AGFL. */
static int
new_block(const struct tree *tr, unsigned level, struct xfs_alloc_buf **out)
{
        struct xfs_alloc_trans *t = tr->t;
        struct xfs_alloc_buf *b;
        uint32_t agb;
        int error = agfl_take(t, &agb);

        if (error != 0)
                return error;
        if ((b = cached(t, agb)) == NULL) {
                if (t->used == XFS_ALLOC_BLOCKS)
                        return EOPNOTSUPP;
                b = &t->blocks[t->used++];
        }
        b->daddr = (t->base + agb) * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        b->size = XFS_BLOCK_SIZE;
        b->type = XFS_BLFT_BTREE;
        b->agb = agb;
        memset(b->data, 0, XFS_BLOCK_SIZE);
        store_be32(b->data, tr->magic);
        store_be16(b->data + 4, (uint16_t)level);
        store_be32(b->data + 8, NULL_AGBLOCK);
        store_be32(b->data + 12, NULL_AGBLOCK);
        b->dirty = UINT32_MAX;
        set_field(&t->agf, AGF_BTREEBLKS, agf_get(t, AGF_BTREEBLKS) + 1);
        *out = b;
        return 0;
}

/* Return an emptied tree block to the AGFL; its image is not written. */
static int
free_block(const struct tree *tr, struct xfs_alloc_buf *b)
{
        struct xfs_alloc_trans *t = tr->t;
        int error = agfl_put(t, b->agb);

        if (error != 0)
                return error;
        set_field(&t->agf, AGF_BTREEBLKS, agf_get(t, AGF_BTREEBLKS) - 1);
        b->agb = NULL_AGBLOCK;
        b->dirty = 0;
        return 0;
}

/*
 * Descend to the leaf where key belongs. The leaf slot is the first
 * record not below key; *exact says whether that record equals it.
 */
static int
lookup(const struct tree *tr, struct xfs_alloc_rec key, struct path *path, int *exact)
{
        uint32_t agb = agf_get(tr->t, AGF_ROOTS + 4 * tr->which);
        unsigned levels = depth(tr);

        if (levels == 0 || levels > MAX_DEPTH)
                return EIO;
        for (unsigned level = levels; level-- > 0;) {
                struct xfs_alloc_buf *b;
                unsigned n, slot = 0;
                int error = get_block(tr, agb, level, &b);

                if (error != 0)
                        return error;
                n = nrecs(b);
                path->block[level] = b;
                if (level == 0) {
                        while (slot < n && compare(tr, entry_rec(b, slot), key) < 0)
                                slot++;
                        path->slot[0] = slot;
                        *exact = slot < n && compare(tr, entry_rec(b, slot), key) == 0;
                        return 0;
                }
                while (slot + 1 < n && compare(tr, entry_rec(b, slot + 1), key) <= 0)
                        slot++;
                path->slot[level] = slot;
                agb = xfs_be32(pointer(b, slot));
        }
        return EIO;
}

/* Copy a block's first key into its parent, as far up as it changed. */
static void
fix_keys(const struct tree *tr, struct path *path, unsigned level)
{
        for (unsigned up = level + 1; up < depth(tr); up++) {
                struct xfs_alloc_buf *child = path->block[up - 1], *parent = path->block[up];
                unsigned slot = path->slot[up];

                if (nrecs(child) == 0 || memcmp(entry(parent, slot), entry(child, 0), 8) == 0)
                        return;
                memcpy(entry(parent, slot), entry(child, 0), 8);
                touch(parent, HEADER + 8 * slot, 8);
                if (slot != 0)
                        return;
        }
}

static void
put_entry(struct xfs_alloc_buf *b, unsigned level, unsigned i, const unsigned char *key,
    uint32_t ptr)
{
        memcpy(entry(b, i), key, 8);
        touch(b, HEADER + 8 * i, 8);
        if (level != 0) {
                store_be32(pointer(b, i), ptr);
                touch(b, PTRS + 4 * i, 4);
        }
}

/* Open a gap of count entries at i, or close one with count negative. */
static void
shift_entries(struct xfs_alloc_buf *b, unsigned level, unsigned i, int count)
{
        unsigned n = nrecs(b), moved = n - i;
        unsigned to = (unsigned)((int)i + count);

        memmove(entry(b, to), entry(b, i), 8 * moved);
        touch(b, HEADER + 8 * (to < i ? to : i), 8 * (moved + (count < 0 ? -count : count)));
        if (level != 0) {
                memmove(pointer(b, to), pointer(b, i), 4 * moved);
                touch(b, PTRS + 4 * (to < i ? to : i), 4 * (moved + (count < 0 ? -count : count)));
        }
        if (count < 0) {
                memset(entry(b, n + count), 0, 8 * -count);
                if (level != 0)
                        memset(pointer(b, n + count), 0, 4 * -count);
        }
        set_nrecs(b, (unsigned)((int)n + count));
}

/* Move entries [i, n) of from to the end of to. */
static void
move_tail(struct xfs_alloc_buf *from, struct xfs_alloc_buf *to, unsigned level, unsigned i)
{
        unsigned n = nrecs(from), m = nrecs(to);

        for (unsigned k = i; k < n; k++)
                put_entry(to, level, m + k - i, entry(from, k),
                    level != 0 ? xfs_be32(pointer(from, k)) : 0);
        set_nrecs(to, m + n - i);
        memset(entry(from, i), 0, 8 * (n - i));
        touch(from, HEADER + 8 * i, 8 * (n - i));
        if (level != 0) {
                memset(pointer(from, i), 0, 4 * (n - i));
                touch(from, PTRS + 4 * i, 4 * (n - i));
        }
        set_nrecs(from, i);
}

static void
set_sibling(struct xfs_alloc_buf *b, unsigned offset, uint32_t agb)
{
        set_field(b, offset, agb);
}

/*
 * Insert key (with ptr, above the leaves) at path's slot on level, split
 * the block when it is full, and carry the new block's key upward. A
 * root that splits gets a new root above it.
 */
static int
insert_at(const struct tree *tr, struct path *path, unsigned level,
    const unsigned char *key, uint32_t ptr)
{
        struct xfs_alloc_trans *t = tr->t;
        struct xfs_alloc_buf *b = path->block[level], *right, *next;
        unsigned slot = path->slot[level], n = nrecs(b), keep = n / 2;
        unsigned char moved[8];
        int error;

        if (n < max_entries(level)) {
                shift_entries(b, level, slot, 1);
                put_entry(b, level, slot, key, ptr);
                fix_keys(tr, path, level);
                return 0;
        }
        if (level + 1 == depth(tr) && depth(tr) == MAX_DEPTH)
                return EOPNOTSUPP;
        if ((error = new_block(tr, level, &right)) != 0)
                return error;
        move_tail(b, right, level, keep);
        if (slot <= keep) {
                shift_entries(b, level, slot, 1);
                put_entry(b, level, slot, key, ptr);
        } else {
                shift_entries(right, level, slot - keep, 1);
                put_entry(right, level, slot - keep, key, ptr);
        }
        if (xfs_be32(b->data + 12) != NULL_AGBLOCK) {
                if ((error = get_block(tr, xfs_be32(b->data + 12), level, &next)) != 0)
                        return error;
                set_sibling(next, 8, right->agb);
        }
        set_sibling(right, 12, xfs_be32(b->data + 12));
        set_sibling(right, 8, b->agb);
        set_sibling(b, 12, right->agb);
        if (slot == 0)
                fix_keys(tr, path, level);
        memcpy(moved, entry(right, 0), 8);

        if (level + 1 < depth(tr)) {
                path->slot[level + 1]++;
                return insert_at(tr, path, level + 1, moved, right->agb);
        }
        /* The root split: a new root holds both halves. */
        struct xfs_alloc_buf *root;

        if ((error = new_block(tr, level + 1, &root)) != 0)
                return error;
        put_entry(root, level + 1, 0, entry(b, 0), b->agb);
        put_entry(root, level + 1, 1, moved, right->agb);
        set_nrecs(root, 2);
        set_field(&t->agf, AGF_ROOTS + 4 * tr->which, root->agb);
        set_field(&t->agf, AGF_LEVELS + 4 * tr->which, level + 2);
        return 0;
}

/*
 * Remove the entry at path's slot on level. A block left below half full
 * borrows from a sibling under the same parent, or joins it; the parent
 * then loses an entry in turn. A root node left with one child gives way
 * to that child.
 */
static int
delete_at(const struct tree *tr, struct path *path, unsigned level)
{
        struct xfs_alloc_trans *t = tr->t;
        struct xfs_alloc_buf *b = path->block[level], *parent, *left, *right, *next;
        unsigned slot = path->slot[level], half = max_entries(level) / 2, ps;
        int error;

        shift_entries(b, level, slot + 1, -1);
        if (level + 1 == depth(tr)) {
                if (level != 0 && nrecs(b) == 1) {
                        uint32_t child = xfs_be32(pointer(b, 0));

                        set_field(&t->agf, AGF_ROOTS + 4 * tr->which, child);
                        set_field(&t->agf, AGF_LEVELS + 4 * tr->which, level);
                        return free_block(tr, b);
                }
                return 0;
        }
        if (slot == 0)
                fix_keys(tr, path, level);
        if (nrecs(b) >= half)
                return 0;

        parent = path->block[level + 1];
        ps = path->slot[level + 1];
        if (ps > 0) {
                if ((error = get_block(tr, xfs_be32(pointer(parent, ps - 1)), level, &left)) != 0)
                        return error;
                if (nrecs(left) > half) {
                        unsigned last = nrecs(left) - 1;

                        shift_entries(b, level, 0, 1);
                        put_entry(b, level, 0, entry(left, last),
                            level != 0 ? xfs_be32(pointer(left, last)) : 0);
                        shift_entries(left, level, last + 1, -1);
                        memcpy(entry(parent, ps), entry(b, 0), 8);
                        touch(parent, HEADER + 8 * ps, 8);
                        return 0;
                }
        }
        if (ps + 1 < nrecs(parent)) {
                if ((error = get_block(tr, xfs_be32(pointer(parent, ps + 1)), level, &right)) != 0)
                        return error;
                if (nrecs(right) > half) {
                        unsigned n = nrecs(b);

                        put_entry(b, level, n, entry(right, 0),
                            level != 0 ? xfs_be32(pointer(right, 0)) : 0);
                        set_nrecs(b, n + 1);
                        shift_entries(right, level, 1, -1);
                        memcpy(entry(parent, ps + 1), entry(right, 0), 8);
                        touch(parent, HEADER + 8 * (ps + 1), 8);
                        if (n == 0)
                                fix_keys(tr, path, level);
                        return 0;
                }
        } else if (ps == 0) {
                return EIO;             /* a parent other than the root has one child */
        }

        /* Join: the right block of the pair empties into the left one. */
        if (ps > 0) {
                right = b;
                path->slot[level + 1] = ps;
        } else {
                left = b;
                path->slot[level + 1] = ps + 1;
        }
        move_tail(right, left, level, 0);
        if (xfs_be32(right->data + 12) != NULL_AGBLOCK) {
                if ((error = get_block(tr, xfs_be32(right->data + 12), level, &next)) != 0)
                        return error;
                set_sibling(next, 8, left->agb);
        }
        set_sibling(left, 12, xfs_be32(right->data + 12));
        if ((error = free_block(tr, right)) != 0)
                return error;
        return delete_at(tr, path, level + 1);
}

static int
tree_insert(const struct tree *tr, struct xfs_alloc_rec rec)
{
        struct path path;
        unsigned char key[8];
        int exact, error = lookup(tr, rec, &path, &exact);

        if (error != 0)
                return error;
        if (exact)
                return EIO;
        store_be32(key, rec.start);
        store_be32(key + 4, rec.count);
        return insert_at(tr, &path, 0, key, 0);
}

static int
tree_delete(const struct tree *tr, struct xfs_alloc_rec rec)
{
        struct path path;
        int exact, error = lookup(tr, rec, &path, &exact);

        if (error != 0)
                return error;
        return exact ? delete_at(tr, &path, 0) : EIO;
}

/* Change a record whose place in the tree's order stays the same. */
static int
tree_update(const struct tree *tr, struct xfs_alloc_rec old, struct xfs_alloc_rec rec)
{
        struct path path;
        unsigned char key[8];
        int exact, error = lookup(tr, old, &path, &exact);

        if (error != 0)
                return error;
        if (!exact)
                return EIO;
        store_be32(key, rec.start);
        store_be32(key + 4, rec.count);
        put_entry(path.block[0], 0, path.slot[0], key, 0);
        fix_keys(tr, &path, 0);
        return 0;
}

/* The free extents around block agb in the by-block tree. */
static int
neighbours(const struct tree *bno, uint32_t agb, struct xfs_alloc_rec *prev,
    struct xfs_alloc_rec *next, int *has_prev, int *has_next)
{
        struct path path;
        struct xfs_alloc_buf *leaf, *sib;
        int exact, error = lookup(bno, (struct xfs_alloc_rec){ agb, 0 }, &path, &exact);

        if (error != 0)
                return error;
        if (exact)
                return EIO;             /* agb is already free */
        leaf = path.block[0];
        *has_prev = *has_next = 0;
        if (path.slot[0] > 0) {
                *prev = entry_rec(leaf, path.slot[0] - 1);
                *has_prev = 1;
        } else if (xfs_be32(leaf->data + 8) != NULL_AGBLOCK) {
                if ((error = get_block(bno, xfs_be32(leaf->data + 8), 0, &sib)) != 0)
                        return error;
                *prev = entry_rec(sib, nrecs(sib) - 1);
                *has_prev = 1;
        }
        if (path.slot[0] < nrecs(leaf)) {
                *next = entry_rec(leaf, path.slot[0]);
                *has_next = 1;
        } else if (xfs_be32(leaf->data + 12) != NULL_AGBLOCK) {
                if ((error = get_block(bno, xfs_be32(leaf->data + 12), 0, &sib)) != 0)
                        return error;
                *next = entry_rec(sib, 0);
                *has_next = 1;
        }
        return 0;
}

/* The longest free extent: the last by-count record, or none. */
static int
longest(const struct tree *cnt, struct xfs_alloc_rec *rec)
{
        uint32_t agb = agf_get(cnt->t, AGF_ROOTS + 4);

        for (unsigned level = depth(cnt); level-- > 0;) {
                struct xfs_alloc_buf *b;
                int error = get_block(cnt, agb, level, &b);

                if (error != 0)
                        return error;
                if (nrecs(b) == 0) {
                        *rec = (struct xfs_alloc_rec){ 0, 0 };
                        return 0;
                }
                if (level == 0) {
                        *rec = entry_rec(b, nrecs(b) - 1);
                        return 0;
                }
                agb = xfs_be32(pointer(b, nrecs(b) - 1));
        }
        return EIO;
}

static int
update_longest(const struct tree *cnt)
{
        struct xfs_alloc_rec rec;
        int error = longest(cnt, &rec);

        if (error == 0)
                set_field(&cnt->t->agf, AGF_LONGEST, rec.count);
        return error;
}

/*
 * Keep a block on the AGFL for every level of both trees and one more for
 * each, enough for one free's splits. Blocks come from the end of the
 * longest free extent; its records change before the AGFL is counted
 * again, since that can split the by-count tree too.
 */
static int
refill(struct xfs_alloc_trans *t, const struct tree *bno, const struct tree *cnt)
{
        for (unsigned round = 0;; round++) {
                uint32_t need = depth(bno) + depth(cnt) + 2;
                uint32_t have = agf_get(t, AGF_FLCOUNT);
                struct xfs_alloc_rec big, rest;
                uint32_t take;
                int error;

                if (have >= need)
                        return 0;
                if (round == 2 * MAX_DEPTH + 2)
                        return EOPNOTSUPP;
                if (need > t->slots)
                        return EOPNOTSUPP;
                if ((error = longest(cnt, &big)) != 0)
                        return error;
                if (big.count == 0)
                        return ENOSPC;
                take = need - have < big.count ? need - have : big.count;
                for (uint32_t i = 0; i < take; i++)
                        if ((error = agfl_put(t, big.start + big.count - take + i)) != 0)
                                return error;
                set_field(&t->agf, AGF_FREEBLKS, agf_get(t, AGF_FREEBLKS) - take);
                rest = (struct xfs_alloc_rec){ big.start, big.count - take };
                error = rest.count != 0 ? tree_update(bno, big, rest) : tree_delete(bno, big);
                if (error == 0)
                        error = tree_delete(cnt, big);
                if (error == 0 && rest.count != 0)
                        error = tree_insert(cnt, rest);
                if (error == 0)
                        error = update_longest(cnt);
                if (error != 0)
                        return error;
        }
}

int
xfs_alloc_begin(struct xfs_alloc_trans *t, struct xfs_mount *xm, uint32_t ag)
{
        const unsigned fs_basic = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        const unsigned ss_basic = xm->sector_size / XFS_LOG_BASIC;
        uint32_t first, last, count;
        int error;

        if (ag >= xm->agcount || xm->sector_size != xm->dev->bd_secsize)
                return ag >= xm->agcount ? EIO : EOPNOTSUPP;
        t->xm = xm;
        t->used = 0;
        t->has_agi = 0;
        t->iused = 0;
        t->base = (uint64_t)ag * xm->agblocks;
        t->length = (uint32_t)(xm->blocks - t->base < xm->agblocks ?
            xm->blocks - t->base : xm->agblocks);
        t->slots = xm->sector_size / 4;
        if ((error = load(xm, &t->sb, 0, xm->sector_size, XFS_BLFT_SB)) != 0 ||
            (error = load(xm, &t->agf, t->base * fs_basic + ss_basic, xm->sector_size,
                XFS_BLFT_AGF)) != 0 ||
            (error = load(xm, &t->agfl, t->base * fs_basic + 3 * ss_basic, xm->sector_size,
                XFS_BLFT_AGFL)) != 0)
                return error;
        first = agf_get(t, AGF_FLFIRST);
        last = agf_get(t, AGF_FLLAST);
        count = agf_get(t, AGF_FLCOUNT);
        if (xfs_be32(t->agf.data) != AGF_MAGIC || agf_get(t, 4) != 1 ||
            agf_get(t, 8) != ag || agf_get(t, 12) != t->length ||
            first >= t->slots || last >= t->slots || count > t->slots ||
            (first + count + t->slots - 1) % t->slots != last)
                return EIO;
        return 0;
}

int
xfs_alloc_free(struct xfs_alloc_trans *t, uint32_t agb, uint32_t length)
{
        const struct tree bno = { t, 0, ABTB_MAGIC }, cnt = { t, 1, ABTC_MAGIC };
        struct xfs_alloc_rec prev, next, merged;
        uint64_t fdblocks;
        int has_prev, has_next, left, right, error;

        if (length == 0 || !valid_agb(t, agb) || length > t->length - agb)
                return EIO;
        if ((error = neighbours(&bno, agb, &prev, &next, &has_prev, &has_next)) != 0)
                return error;
        if ((has_prev && prev.start + (uint64_t)prev.count > agb) ||
            (has_next && agb + (uint64_t)length > next.start))
                return EIO;
        fdblocks = xfs_be64(t->sb.data + 144) + length;
        if (fdblocks > t->xm->blocks)
                return EIO;
        set_field(&t->sb, 144, (uint32_t)(fdblocks >> 32));
        set_field(&t->sb, 148, (uint32_t)fdblocks);
        error = refill(t, &bno, &cnt);
        /*
         * An AG too full to refill the free list from its own free space
         * feeds the list from the start of the extent being freed. The
         * blocks still count as free in the superblock.
         */
        while (error == ENOSPC && length != 0) {
                if ((error = agfl_put(t, agb)) != 0)
                        return error;
                agb++;
                length--;
                error = refill(t, &bno, &cnt);
        }
        if (error != 0 || length == 0)
                return error;
        /* Refilling may have used or shortened a neighbour. */
        if ((error = neighbours(&bno, agb, &prev, &next, &has_prev, &has_next)) != 0)
                return error;
        merged = (struct xfs_alloc_rec){ agb, length };
        left = has_prev && prev.start + prev.count == agb;
        right = has_next && agb + length == next.start;
        if (left) {
                merged.start = prev.start;
                merged.count += prev.count;
        }
        if (right)
                merged.count += next.count;

        /* The merged neighbours leave the by-count order first. */
        if ((left && (error = tree_delete(&cnt, prev)) != 0) ||
            (right && (error = tree_delete(&cnt, next)) != 0))
                return error;
        if (left)
                error = tree_update(&bno, prev, merged);
        else if (right)
                error = tree_update(&bno, next, merged);
        else
                error = tree_insert(&bno, merged);
        if (error == 0 && left && right)
                error = tree_delete(&bno, next);
        if (error == 0)
                error = tree_insert(&cnt, merged);
        if (error == 0)
                error = update_longest(&cnt);
        if (error != 0)
                return error;
        set_field(&t->agf, AGF_FREEBLKS, agf_get(t, AGF_FREEBLKS) + length);
        return 0;
}

/* The first record at or after key, crossing into the next leaf. */
static int
ceiling(const struct tree *cnt, struct xfs_alloc_rec key, struct xfs_alloc_rec *rec, int *found)
{
        struct path path;
        struct xfs_alloc_buf *leaf;
        int exact, error = lookup(cnt, key, &path, &exact);

        if (error != 0)
                return error;
        leaf = path.block[0];
        *found = 0;
        if (path.slot[0] == nrecs(leaf)) {
                if (xfs_be32(leaf->data + 12) == NULL_AGBLOCK)
                        return 0;
                if ((error = get_block(cnt, xfs_be32(leaf->data + 12), 0, &leaf)) != 0)
                        return error;
                if (nrecs(leaf) == 0)
                        return EIO;
                path.slot[0] = 0;
        }
        *rec = entry_rec(leaf, path.slot[0]);
        *found = 1;
        return 0;
}

/* The free extent holding block agb, if there is one. */
static int
containing(const struct tree *bno, uint32_t agb, struct xfs_alloc_rec *rec, int *found)
{
        struct path path;
        struct xfs_alloc_buf *leaf;
        int exact, error;

        *found = 0;
        if (!valid_agb(bno->t, agb))
                return 0;
        if ((error = lookup(bno, (struct xfs_alloc_rec){ agb, 0 }, &path, &exact)) != 0)
                return error;
        leaf = path.block[0];
        if (exact) {
                *rec = entry_rec(leaf, path.slot[0]);
                *found = 1;
                return 0;
        }
        if (path.slot[0] > 0) {
                *rec = entry_rec(leaf, path.slot[0] - 1);
        } else if (xfs_be32(leaf->data + 8) != NULL_AGBLOCK) {
                if ((error = get_block(bno, xfs_be32(leaf->data + 8), 0, &leaf)) != 0)
                        return error;
                if (nrecs(leaf) == 0)
                        return EIO;
                *rec = entry_rec(leaf, nrecs(leaf) - 1);
        } else {
                return 0;
        }
        *found = agb - rec->start < rec->count;
        return 0;
}

/*
 * Take [start, start + n) out of free extent rec: what is left on either
 * side stays free, and the free counts drop by n.
 */
static int
carve(struct xfs_alloc_trans *t, const struct tree *bno, const struct tree *cnt,
    struct xfs_alloc_rec rec, uint32_t start, uint32_t n)
{
        struct xfs_alloc_rec left, right;
        uint64_t fdblocks;
        int error;

        left = (struct xfs_alloc_rec){ rec.start, start - rec.start };
        right = (struct xfs_alloc_rec){ start + n, rec.start + rec.count - start - n };
        if ((error = tree_delete(cnt, rec)) != 0)
                return error;
        if (left.count != 0)
                error = tree_update(bno, rec, left);
        else if (right.count != 0)
                error = tree_update(bno, rec, right);
        else
                error = tree_delete(bno, rec);
        if (error == 0 && left.count != 0 && right.count != 0)
                error = tree_insert(bno, right);
        if (error == 0 && left.count != 0)
                error = tree_insert(cnt, left);
        if (error == 0 && right.count != 0)
                error = tree_insert(cnt, right);
        if (error == 0)
                error = update_longest(cnt);
        if (error != 0)
                return error;
        fdblocks = xfs_be64(t->sb.data + 144);
        if (fdblocks < n || agf_get(t, AGF_FREEBLKS) < n)
                return EIO;
        fdblocks -= n;
        set_field(&t->sb, 144, (uint32_t)(fdblocks >> 32));
        set_field(&t->sb, 148, (uint32_t)fdblocks);
        set_field(&t->agf, AGF_FREEBLKS, agf_get(t, AGF_FREEBLKS) - n);
        return 0;
}

/*
 * Allocate between minlen and maxlen blocks: at agb itself when the free
 * extent there is long enough, else from the start of the shortest extent
 * of maxlen blocks or more, else the longest extent of minlen or more.
 * Takes from free space only after the AGFL is full enough for the
 * splits that this and a later free may need.
 */
int
xfs_alloc_alloc(struct xfs_alloc_trans *t, uint32_t agb, uint32_t minlen, uint32_t maxlen,
    uint32_t *got, uint32_t *length)
{
        const struct tree bno = { t, 0, ABTB_MAGIC }, cnt = { t, 1, ABTC_MAGIC };
        struct xfs_alloc_rec rec;
        uint32_t start, n;
        int found, error;

        if (minlen == 0 || minlen > maxlen)
                return EINVAL;
        if ((error = refill(t, &bno, &cnt)) != 0)
                return error;
        if ((error = containing(&bno, agb, &rec, &found)) != 0)
                return error;
        if (found && rec.start + rec.count - agb >= minlen) {
                start = agb;
                n = rec.start + rec.count - agb;
        } else {
                if ((error = ceiling(&cnt, (struct xfs_alloc_rec){ 0, maxlen }, &rec,
                    &found)) != 0)
                        return error;
                if (!found && (error = longest(&cnt, &rec)) != 0)
                        return error;
                if (rec.count < minlen)
                        return ENOSPC;
                start = rec.start;
                n = rec.count;
        }
        if (n > maxlen)
                n = maxlen;
        if ((error = carve(t, &bno, &cnt, rec, start, n)) != 0)
                return error;
        *got = start;
        *length = n;
        return 0;
}

/*
 * Allocate len blocks at a multiple of align, ending at or below limit:
 * at near rounded up when that run is free, else in the shortest free
 * extent that holds such a run. The by-count tree is walked in order
 * from the extents of len blocks, as far as the transaction can hold its
 * leaves (EOPNOTSUPP past that).
 */
int
xfs_alloc_aligned(struct xfs_alloc_trans *t, uint32_t near, uint32_t len, uint32_t align,
    uint32_t limit, uint32_t *got)
{
        const struct tree bno = { t, 0, ABTB_MAGIC }, cnt = { t, 1, ABTC_MAGIC };
        struct xfs_alloc_rec rec;
        struct xfs_alloc_buf *leaf;
        struct path path;
        uint64_t start;
        unsigned slot;
        int found, exact, error;

        if (len == 0 || align == 0)
                return EINVAL;
        if (limit > t->length)
                limit = t->length;
        if ((error = refill(t, &bno, &cnt)) != 0)
                return error;
        start = ((uint64_t)near + align - 1) / align * align;
        if (start + len <= limit) {
                if ((error = containing(&bno, (uint32_t)start, &rec, &found)) != 0)
                        return error;
                if (found && start + len <= (uint64_t)rec.start + rec.count)
                        goto take;
        }
        if ((error = lookup(&cnt, (struct xfs_alloc_rec){ 0, len }, &path, &exact)) != 0)
                return error;
        leaf = path.block[0];
        slot = path.slot[0];
        for (;;) {
                if (slot == nrecs(leaf)) {
                        if (xfs_be32(leaf->data + 12) == NULL_AGBLOCK)
                                return ENOSPC;
                        if ((error = get_block(&cnt, xfs_be32(leaf->data + 12), 0,
                            &leaf)) != 0)
                                return error;
                        if (nrecs(leaf) == 0)
                                return EIO;
                        slot = 0;
                }
                rec = entry_rec(leaf, slot++);
                start = ((uint64_t)rec.start + align - 1) / align * align;
                if (start + len <= (uint64_t)rec.start + rec.count && start + len <= limit)
                        break;
        }
take:
        if ((error = carve(t, &bno, &cnt, rec, (uint32_t)start, len)) != 0)
                return error;
        *got = (uint32_t)start;
        return 0;
}

static int
log_buffer(struct xfs_alloc_buf *b, struct xfs_log_vector *v, size_t cap, size_t *count,
    size_t *payload)
{
        unsigned chunks = b->size / XFS_BUF_CHUNK;
        int bytes;

        if (b->dirty == 0)
                return 0;
        bytes = xfs_log_encode_buffer_chunks(b->format, sizeof(b->format), b->daddr,
            b->size / XFS_LOG_BASIC, b->type, b->dirty);
        if (bytes < 0)
                return EINVAL;
        if (*count == cap)
                return EOPNOTSUPP;
        v[(*count)++] = (struct xfs_log_vector){ b->format, (size_t)bytes };
        *payload += XFS_LOG_OP_SIZE + (size_t)bytes;
        for (unsigned i = 0; i < chunks;) {
                unsigned run = 0;

                if (((b->dirty >> i) & 1) == 0) {
                        i++;
                        continue;
                }
                while (i + run < chunks && ((b->dirty >> (i + run)) & 1) != 0)
                        run++;
                if (*count == cap)
                        return EOPNOTSUPP;
                v[(*count)++] = (struct xfs_log_vector){ b->data + i * XFS_BUF_CHUNK,
                        run * XFS_BUF_CHUNK };
                *payload += XFS_LOG_OP_SIZE + run * XFS_BUF_CHUNK;
                i += run;
        }
        return 0;
}

int
xfs_alloc_log(struct xfs_alloc_trans *t, struct xfs_log_vector *v, size_t cap,
    size_t *count, size_t *payload)
{
        int error = log_buffer(&t->sb, v, cap, count, payload);

        if (error == 0)
                error = log_buffer(&t->agf, v, cap, count, payload);
        if (error == 0)
                error = log_buffer(&t->agfl, v, cap, count, payload);
        for (unsigned i = 0; i < t->used && error == 0; i++)
                error = log_buffer(&t->blocks[i], v, cap, count, payload);
        if (error == 0 && t->has_agi)
                error = log_buffer(&t->agi, v, cap, count, payload);
        for (unsigned i = 0; i < t->iused && error == 0; i++)
                error = log_buffer(&t->iblocks[i], v, cap, count, payload);
        return error;
}

static int
write_buffer(struct xfs_mount *xm, const struct xfs_alloc_buf *b)
{
        struct buf *bp;
        int error;

        if (b->dirty == 0)
                return 0;
        error = bread(xm->dev, b->daddr * XFS_LOG_BASIC / xm->dev->bd_secsize, b->size, &bp);
        if (error != 0)
                return error;
        memcpy(bp->b_data, b->data, b->size);
        return bwrite(bp);
}

/* Write the changed buffers home after their checkpoint; the caller flushes. */
int
xfs_alloc_write_home(struct xfs_alloc_trans *t)
{
        int error = write_buffer(t->xm, &t->sb);

        if (error == 0)
                error = write_buffer(t->xm, &t->agf);
        if (error == 0)
                error = write_buffer(t->xm, &t->agfl);
        for (unsigned i = 0; i < t->used && error == 0; i++)
                error = write_buffer(t->xm, &t->blocks[i]);
        if (error == 0 && t->has_agi)
                error = write_buffer(t->xm, &t->agi);
        for (unsigned i = 0; i < t->iused && error == 0; i++)
                error = write_buffer(t->xm, &t->iblocks[i]);
        if (error == 0) {
                t->xm->fdblocks = xfs_be64(t->sb.data + 144);
                t->xm->ifree = xfs_be64(t->sb.data + 136);
                t->xm->icount = xfs_be64(t->sb.data + 128);
        }
        return error;
}

/*
 * The inode B+tree of the same group. Leaf records are the first inode of
 * a 64-inode chunk, its free count and a mask of its free inodes; node
 * entries are first inodes and child pointers.
 */
#define AGI_MAGIC       0x58414749u
#define IABT_MAGIC      0x49414254u
#define AGI_COUNT       16
#define AGI_ROOT        20
#define AGI_LEVEL       24
#define AGI_FREECOUNT   28
#define AGI_NEWINO      32
#define INOBT_NODE_MAX  ((XFS_BLOCK_SIZE - HEADER) / 8)
#define INOBT_LEAF_MAX  ((XFS_BLOCK_SIZE - HEADER) / 16)

static unsigned
popcount64(uint64_t v)
{
        unsigned n = 0;

        for (; v != 0; v &= v - 1)
                n++;
        return n;
}

/* Read the group's AGI into the transaction and check it. */
int
xfs_ialloc_begin(struct xfs_alloc_trans *t)
{
        struct xfs_mount *xm = t->xm;
        const unsigned ss_basic = xm->sector_size / XFS_LOG_BASIC;
        const uint32_t ag = (uint32_t)(t->base / xm->agblocks);
        int error = load(xm, &t->agi, t->base * (XFS_BLOCK_SIZE / XFS_LOG_BASIC) +
            2 * ss_basic, xm->sector_size, XFS_BLFT_AGI);

        if (error != 0)
                return error;
        if (xfs_be32(t->agi.data) != AGI_MAGIC || xfs_be32(t->agi.data + 4) != 1 ||
            xfs_be32(t->agi.data + 8) != ag || xfs_be32(t->agi.data + 12) != t->length ||
            xfs_be32(t->agi.data + AGI_LEVEL) == 0 ||
            xfs_be32(t->agi.data + AGI_LEVEL) > MAX_DEPTH ||
            !valid_agb(t, xfs_be32(t->agi.data + AGI_ROOT)) ||
            xfs_be32(t->agi.data + AGI_FREECOUNT) > xfs_be32(t->agi.data + AGI_COUNT))
                return EIO;
        t->has_agi = 1;
        t->iused = 0;
        return 0;
}

static int
valid_iblock(const struct xfs_alloc_trans *t, const unsigned char *p, uint32_t agb,
    unsigned level)
{
        const unsigned n = xfs_be16(p + 6);

        return xfs_be32(p) == IABT_MAGIC && xfs_be16(p + 4) == level &&
            n <= (level == 0 ? INOBT_LEAF_MAX : INOBT_NODE_MAX) &&
            (n != 0 || (level == 0 && agb == xfs_be32(t->agi.data + AGI_ROOT)));
}

/* Read inode B+tree block agb at level, without keeping it. */
static int
peek_iblock(struct xfs_alloc_trans *t, uint32_t agb, unsigned level, unsigned char *p)
{
        struct xfs_mount *xm = t->xm;
        struct buf *bp;
        int error;

        if (!valid_agb(t, agb))
                return EIO;
        error = bread(xm->dev, (t->base + agb) * (XFS_BLOCK_SIZE / xm->dev->bd_secsize),
            XFS_BLOCK_SIZE, &bp);
        if (error != 0)
                return error;
        memcpy(p, bp->b_data, XFS_BLOCK_SIZE);
        brelse(bp);
        return valid_iblock(t, p, agb, level) ? 0 : EIO;
}

/*
 * Take the lowest free inode of the first chunk that has one, walking the
 * leaves from the left. ENOSPC when the group has no free inode; the
 * caller then tries another group, and then gives one a new chunk.
 */
int
xfs_ialloc_take(struct xfs_alloc_trans *t, uint32_t *agino)
{
        unsigned char *p;
        uint32_t agb = xfs_be32(t->agi.data + AGI_ROOT), free;
        unsigned level = xfs_be32(t->agi.data + AGI_LEVEL), leaves = 0;
        uint64_t ifree = xfs_be64(t->sb.data + 136);
        int error;

        if (!t->has_agi)
                return EINVAL;
        free = xfs_be32(t->agi.data + AGI_FREECOUNT);
        if (free == 0)
                return ENOSPC;
        if (ifree == 0 || t->iused == XFS_IALLOC_BLOCKS)
                return EIO;
        p = kmem_alloc(XFS_BLOCK_SIZE, KM_SLEEP);
        while (level-- > 1) {
                if ((error = peek_iblock(t, agb, level, p)) != 0)
                        goto out;
                agb = xfs_be32(p + HEADER + INOBT_NODE_MAX * 4);
        }
        for (;;) {
                unsigned n;

                if ((error = peek_iblock(t, agb, 0, p)) != 0)
                        goto out;
                n = xfs_be16(p + 6);
                for (unsigned i = 0; i < n; i++) {
                        const unsigned char *r = p + HEADER + 16 * i;
                        uint64_t mask = xfs_be64(r + 8);

                        if (xfs_be32(r + 4) != popcount64(mask)) {
                                error = EIO;
                                goto out;
                        }
                        if (mask != 0) {
                                struct xfs_alloc_buf *b = &t->iblocks[t->iused];
                                unsigned bit = 0;

                                while (((mask >> bit) & 1) == 0)
                                        bit++;
                                if ((error = load(t->xm, b, (t->base + agb) *
                                    (XFS_BLOCK_SIZE / XFS_LOG_BASIC), XFS_BLOCK_SIZE,
                                    XFS_BLFT_BTREE)) != 0)
                                        goto out;
                                if (memcmp(b->data, p, XFS_BLOCK_SIZE) != 0) {
                                        error = EIO;
                                        goto out;
                                }
                                b->agb = agb;
                                t->iused++;
                                mask &= ~(UINT64_C(1) << bit);
                                store_be32(b->data + HEADER + 16 * i + 8, (uint32_t)(mask >> 32));
                                store_be32(b->data + HEADER + 16 * i + 12, (uint32_t)mask);
                                set_field(b, HEADER + 16 * i + 4, xfs_be32(r + 4) - 1);
                                touch(b, HEADER + 16 * i + 8, 8);
                                set_field(&t->agi, AGI_FREECOUNT, free - 1);
                                ifree--;
                                set_field(&t->sb, 136, (uint32_t)(ifree >> 32));
                                set_field(&t->sb, 140, (uint32_t)ifree);
                                *agino = xfs_be32(r) + bit;
                                goto out;
                        }
                }
                agb = xfs_be32(p + 12);
                /* The AGI counted free inodes the leaves do not have. */
                if (agb == NULL_AGBLOCK || ++leaves > t->length) {
                        error = EIO;
                        goto out;
                }
        }
out:
        kmem_free(p, XFS_BLOCK_SIZE);
        return error;
}

/*
 * Give inode agino back: descend the keys to the leaf whose record holds
 * it, set its free bit and raise the record's, the AGI's and the
 * superblock's free counts. The chunk stays allocated even when all of it
 * is free, which a stock volume allows.
 */
int
xfs_ialloc_give(struct xfs_alloc_trans *t, uint32_t agino)
{
        unsigned char *p;
        uint32_t agb = xfs_be32(t->agi.data + AGI_ROOT);
        unsigned level = xfs_be32(t->agi.data + AGI_LEVEL);
        uint64_t ifree = xfs_be64(t->sb.data + 136);
        struct xfs_alloc_buf *b;
        int error;

        if (!t->has_agi)
                return EINVAL;
        if (t->iused == XFS_IALLOC_BLOCKS)
                return EIO;
        p = kmem_alloc(XFS_BLOCK_SIZE, KM_SLEEP);
        while (level-- > 1) {
                unsigned n, i = 0;

                if ((error = peek_iblock(t, agb, level, p)) != 0)
                        goto out;
                n = xfs_be16(p + 6);
                while (i + 1 < n && xfs_be32(p + HEADER + 4 * (i + 1)) <= agino)
                        i++;
                agb = xfs_be32(p + HEADER + INOBT_NODE_MAX * 4 + 4 * i);
        }
        b = &t->iblocks[t->iused];
        if ((error = peek_iblock(t, agb, 0, p)) != 0 ||
            (error = load(t->xm, b, (t->base + agb) * (XFS_BLOCK_SIZE / XFS_LOG_BASIC),
            XFS_BLOCK_SIZE, XFS_BLFT_BTREE)) != 0)
                goto out;
        error = EIO;
        if (memcmp(b->data, p, XFS_BLOCK_SIZE) != 0)
                goto out;
        for (unsigned i = 0; i < xfs_be16(p + 6); i++) {
                const unsigned char *r = p + HEADER + 16 * i;
                const uint32_t first = xfs_be32(r);
                uint64_t mask = xfs_be64(r + 8);
                const uint32_t free = xfs_be32(t->agi.data + AGI_FREECOUNT);

                if (agino < first || agino - first >= 64)
                        continue;
                if (xfs_be32(r + 4) != popcount64(mask) ||
                    ((mask >> (agino - first)) & 1) != 0 ||
                    free >= xfs_be32(t->agi.data + AGI_COUNT))
                        goto out;
                b->agb = agb;
                t->iused++;
                mask |= UINT64_C(1) << (agino - first);
                store_be32(b->data + HEADER + 16 * i + 8, (uint32_t)(mask >> 32));
                store_be32(b->data + HEADER + 16 * i + 12, (uint32_t)mask);
                set_field(b, HEADER + 16 * i + 4, xfs_be32(r + 4) + 1);
                touch(b, HEADER + 16 * i + 8, 8);
                set_field(&t->agi, AGI_FREECOUNT, free + 1);
                ifree++;
                set_field(&t->sb, 136, (uint32_t)(ifree >> 32));
                set_field(&t->sb, 140, (uint32_t)ifree);
                error = 0;
                break;
        }
out:
        kmem_free(p, XFS_BLOCK_SIZE);
        return error;
}

/* Load an inode tree block into the edit set once. */
static int
get_iblock(struct xfs_alloc_trans *t, uint32_t agb, unsigned level, struct xfs_alloc_buf **out)
{
        struct xfs_alloc_buf *b;
        int error;

        if (!valid_agb(t, agb))
                return EIO;
        for (unsigned i = 0; i < t->iused; i++)
                if (t->iblocks[i].agb == agb) {
                        *out = &t->iblocks[i];
                        return valid_iblock(t, (*out)->data, agb, level) ? 0 : EIO;
                }
        if (t->iused == XFS_IALLOC_BLOCKS)
                return EOPNOTSUPP;
        b = &t->iblocks[t->iused];
        error = load(t->xm, b, (t->base + agb) * (XFS_BLOCK_SIZE / XFS_LOG_BASIC),
            XFS_BLOCK_SIZE, XFS_BLFT_BTREE);
        if (error != 0)
                return error;
        if (!valid_iblock(t, b->data, agb, level))
                return EIO;
        b->agb = agb;
        t->iused++;
        *out = b;
        return 0;
}

/* Inode tree blocks belong to the inode tree, outside the AGFL reserve. */
static int
new_iblock(struct xfs_alloc_trans *t, uint32_t near, unsigned level, struct xfs_alloc_buf **out)
{
        struct xfs_alloc_buf *b;
        uint32_t agb, got;
        int error;

        if (t->iused == XFS_IALLOC_BLOCKS)
                return EOPNOTSUPP;
        if ((error = xfs_alloc_alloc(t, near, 1, 1, &agb, &got)) != 0)
                return error;
        b = &t->iblocks[t->iused++];
        b->daddr = (t->base + agb) * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        b->size = XFS_BLOCK_SIZE;
        b->type = XFS_BLFT_BTREE;
        b->agb = agb;
        memset(b->data, 0, XFS_BLOCK_SIZE);
        store_be32(b->data, IABT_MAGIC);
        store_be16(b->data + 4, (uint16_t)level);
        store_be32(b->data + 8, NULL_AGBLOCK);
        store_be32(b->data + 12, NULL_AGBLOCK);
        b->dirty = UINT32_MAX;
        *out = b;
        return 0;
}

#define INOBT_PTRS (HEADER + INOBT_NODE_MAX * 4)

/* Insert a record into a block with room for it, shifting only live entries. */
static void
put_irecord(struct xfs_alloc_buf *b, unsigned level, unsigned slot,
    const unsigned char *record, uint32_t child)
{
        const unsigned width = level == 0 ? 16 : 4;
        const unsigned n = nrecs(b);
        unsigned char *at = b->data + HEADER + width * slot;

        memmove(at + width, at, width * (n - slot));
        memcpy(at, record, width);
        touch(b, HEADER + width * slot, width * (n - slot + 1));
        if (level != 0) {
                at = b->data + INOBT_PTRS + 4 * slot;
                memmove(at + 4, at, 4 * (n - slot));
                store_be32(at, child);
                touch(b, INOBT_PTRS + 4 * slot, 4 * (n - slot + 1));
        }
        set_nrecs(b, n + 1);
}

static void
fix_ikeys(struct path *path, unsigned level, unsigned levels)
{
        for (unsigned up = level + 1; up < levels; up++) {
                struct xfs_alloc_buf *parent = path->block[up];
                unsigned slot = path->slot[up];
                uint32_t first = xfs_be32(path->block[up - 1]->data + HEADER);

                if (first == xfs_be32(parent->data + HEADER + 4 * slot))
                        return;
                set_field(parent, HEADER + 4 * slot, first);
                if (slot != 0)
                        return;
        }
}

/* Split a full block and splice its new sibling into the level's chain. */
static int
split_iblock(struct xfs_alloc_trans *t, struct xfs_alloc_buf *b, unsigned level,
    struct xfs_alloc_buf **rightp)
{
        const unsigned n = nrecs(b), left = n / 2, width = level == 0 ? 16 : 4;
        const uint32_t next_agb = xfs_be32(b->data + 12);
        struct xfs_alloc_buf *right, *next;
        unsigned offset = HEADER + width * left, bytes = width * (n - left);
        int error;

        if ((error = new_iblock(t, b->agb, level, &right)) != 0)
                return error;
        if (next_agb != NULL_AGBLOCK) {
                if ((error = get_iblock(t, next_agb, level, &next)) != 0)
                        return error;
                if (next == b || xfs_be32(next->data + 8) != b->agb)
                        return EIO;
                set_field(next, 8, right->agb);
        }
        memcpy(right->data + HEADER, b->data + offset, bytes);
        if (level != 0)
                memcpy(right->data + INOBT_PTRS, b->data + INOBT_PTRS + 4 * left,
                    4 * (n - left));
        /*
         * Bytes beyond the old block's new count are unused. Leaving them
         * alone avoids logging half an otherwise unchanged full block.
         */
        set_nrecs(b, left);
        set_nrecs(right, n - left);
        set_field(right, 8, b->agb);
        set_field(right, 12, next_agb);
        set_field(b, 12, right->agb);
        *rightp = right;
        return 0;
}

static int
insert_ichunk(struct xfs_alloc_trans *t, struct path *path, unsigned levels, uint32_t agino)
{
        unsigned char record[16];
        uint32_t child = 0;

        store_be32(record, agino);
        store_be32(record + 4, 64);
        store_be32(record + 8, UINT32_MAX);
        store_be32(record + 12, UINT32_MAX);
        for (unsigned level = 0; level < levels; level++) {
                struct xfs_alloc_buf *b = path->block[level], *right;
                const unsigned slot = path->slot[level];
                int error;

                if (nrecs(b) < (level == 0 ? INOBT_LEAF_MAX : INOBT_NODE_MAX)) {
                        put_irecord(b, level, slot, record, child);
                        fix_ikeys(path, level, levels);
                        return 0;
                }
                if (level + 1 == levels && levels == MAX_DEPTH)
                        return EOPNOTSUPP;
                if ((error = split_iblock(t, b, level, &right)) != 0)
                        return error;
                if (slot < nrecs(b))
                        put_irecord(b, level, slot, record, child);
                else
                        put_irecord(right, level, slot - nrecs(b), record, child);
                fix_ikeys(path, level, levels);
                memcpy(record, right->data + HEADER, 4);
                child = right->agb;
                if (level + 1 < levels) {
                        path->slot[level + 1]++;
                        continue;
                }

                struct xfs_alloc_buf *root;

                if ((error = new_iblock(t, b->agb, level + 1, &root)) != 0)
                        return error;
                put_irecord(root, level + 1, 0, b->data + HEADER, b->agb);
                put_irecord(root, level + 1, 1, record, child);
                set_field(&t->agi, AGI_ROOT, root->agb);
                set_field(&t->agi, AGI_LEVEL, levels + 1);
                return 0;
        }
        return EIO;
}

/* Record a new chunk of 64 free inodes and update the allocation counters. */
int
xfs_ialloc_add(struct xfs_alloc_trans *t, uint32_t agino)
{
        uint32_t agb = xfs_be32(t->agi.data + AGI_ROOT);
        const unsigned levels = xfs_be32(t->agi.data + AGI_LEVEL);
        const uint32_t count = xfs_be32(t->agi.data + AGI_COUNT);
        const uint32_t free = xfs_be32(t->agi.data + AGI_FREECOUNT);
        uint64_t icount = xfs_be64(t->sb.data + 128), ifree = xfs_be64(t->sb.data + 136);
        struct path path;
        unsigned n, i;
        int error;

        if (!t->has_agi)
                return EINVAL;
        if (count > UINT32_MAX - 64 || agino > UINT32_MAX - 63 || ifree > icount ||
            icount > UINT64_MAX - 64)
                return EIO;
        for (unsigned level = levels; level-- > 0;) {
                struct xfs_alloc_buf *b;
                unsigned width = level == 0 ? 16 : 4;

                if ((error = get_iblock(t, agb, level, &b)) != 0)
                        return error;
                n = nrecs(b);
                path.block[level] = b;
                if (level == 0) {
                        for (i = 0; i < n && xfs_be32(b->data + HEADER + width * i) < agino; i++)
                                ;
                        if ((i != 0 && agino - xfs_be32(b->data + HEADER + 16 * (i - 1)) < 64) ||
                            (i != n && xfs_be32(b->data + HEADER + 16 * i) - agino < 64))
                                return EIO;
                        path.slot[level] = i;
                        break;
                }
                for (i = 0; i + 1 < n && xfs_be32(b->data + HEADER + width * (i + 1)) <= agino; i++)
                        ;
                path.slot[level] = i;
                agb = xfs_be32(b->data + INOBT_PTRS + 4 * i);
        }
        if ((error = insert_ichunk(t, &path, levels, agino)) != 0)
                return error;
        set_field(&t->agi, AGI_COUNT, count + 64);
        set_field(&t->agi, AGI_FREECOUNT, free + 64);
        set_field(&t->agi, AGI_NEWINO, agino);
        icount += 64;
        ifree += 64;
        set_field(&t->sb, 128, (uint32_t)(icount >> 32));
        set_field(&t->sb, 132, (uint32_t)icount);
        set_field(&t->sb, 136, (uint32_t)(ifree >> 32));
        set_field(&t->sb, 140, (uint32_t)ifree);
        return 0;
}

/* The head of the AGI unlinked bucket that agino hashes to. */
uint32_t
xfs_iunlink_head(const struct xfs_alloc_trans *t, uint32_t agino)
{
        return xfs_be32(t->agi.data + XFS_AGI_UNLINK + 4 * (agino % 64));
}

void
xfs_iunlink_set_head(struct xfs_alloc_trans *t, uint32_t agino, uint32_t head)
{
        set_field(&t->agi, XFS_AGI_UNLINK + 4 * (agino % 64), head);
}
