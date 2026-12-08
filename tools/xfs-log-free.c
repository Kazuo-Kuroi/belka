/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* Complete extent frees in a private V4 image. */
#include <err.h>
#include <stdlib.h>
#include <string.h>

#include "fs/xfs/xfs_format.h"
#include "xfs-log-replay.h"

#define XFS_AGF_MAGIC       0x58414746u
#define XFS_ABTB_MAGIC      0x41425442u
#define XFS_ABTC_MAGIC      0x41425443u
#define XFS_ALLOC_HEADER    16
#define XFS_ALLOC_RECORD    8
#define XFS_ALLOC_MAX       ((XFS_BLOCK_SIZE - XFS_ALLOC_HEADER) / XFS_ALLOC_RECORD)
#define XFS_ALLOC_NODE_MAX  ((XFS_BLOCK_SIZE - XFS_ALLOC_HEADER) / (XFS_ALLOC_RECORD + 4))
#define XFS_ALLOC_DEPTH     8

struct free_range {
        uint32_t start, blocks;
};

struct free_ag {
        const struct xfs_replay *rp;
        uint64_t base;
        uint32_t number, blocks;
        uint32_t reserved[XFS_BLOCK_SIZE / 4 + 1];
        unsigned reserve_count;
};

struct ag_freelist {
        unsigned char *data;
        unsigned slots, first, last, count;
};

struct alloc_block {
        unsigned char *data;
        uint32_t agb;
        unsigned count;
        size_t first_record;
};

struct alloc_level {
        struct alloc_block *nodes;
        size_t used, capacity;
};

struct alloc_tree {
        struct alloc_level levels[XFS_ALLOC_DEPTH];
        size_t nodes_used;
        struct free_range *records;
        size_t records_used, records_capacity;
        uint32_t prev[XFS_ALLOC_DEPTH], right[XFS_ALLOC_DEPTH];
        uint32_t magic;
        unsigned depth;
};

struct tree_shape {
        size_t blocks[XFS_ALLOC_DEPTH];
        unsigned depth, new_blocks;
};

static int
free_range_valid(const struct free_ag *ag, struct free_range range)
{
        const struct xfs_replay *rp = ag->rp;
        unsigned sectors = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        uint64_t first = (ag->base + range.start) * sectors;
        uint64_t limit = first + (uint64_t)range.blocks * sectors;

        if (range.start >= ag->blocks || range.blocks == 0 ||
            range.blocks > ag->blocks - range.start ||
            (uint64_t)range.start * sectors < 4 * rp->sector_step ||
            (first < rp->log_sector + rp->log_sectors && limit > rp->log_sector))
                return 0;
        for (unsigned i = 0; i < ag->reserve_count; i++) {
                uint32_t block = ag->reserved[i];

                if (block >= range.start && block - range.start < range.blocks)
                        return 0;
        }
        return 1;
}

static void
reserve_block(struct free_ag *ag, uint32_t block)
{
        if (!free_range_valid(ag, (struct free_range){ block, 1 }))
                errx(1, "invalid or duplicate reserved block %u in AG %u",
                    block, ag->number);
        ag->reserved[ag->reserve_count++] = block;
}

static int
by_length(const void *a, const void *b)
{
        const struct free_range *left = a, *right = b;

        if (left->blocks != right->blocks)
                return left->blocks < right->blocks ? -1 : 1;
        return (left->start > right->start) - (left->start < right->start);
}

static void *
grow_array(void *items, size_t *capacity, size_t needed, size_t width)
{
        size_t size = *capacity;

        if (size >= needed)
                return items;
        size = size == 0 ? 16 : size;
        while (size < needed && size <= SIZE_MAX / 2)
                size *= 2;
        if (size < needed || size > SIZE_MAX / width)
                errx(1, "free-space tree is too large");
        items = realloc(items, size * width);
        if (items == NULL)
                err(1, "allocate free-space tree data");
        *capacity = size;
        return items;
}

static void
read_tree_block(const struct free_ag *ag, struct alloc_tree *tree,
    unsigned char *base, uint32_t agb, unsigned level, unsigned char *parent_key)
{
        unsigned maximum = level == 0 ? XFS_ALLOC_MAX : XFS_ALLOC_NODE_MAX;
        unsigned char *block, *keys;
        unsigned count, minimum;
        size_t first = tree->records_used;
        struct alloc_level *nodes = &tree->levels[level];

        if (!free_range_valid(ag, (struct free_range){ agb, 1 }))
                errx(1, "invalid free-space tree block %u in AG %u", agb, ag->number);
        block = base + (uint64_t)agb * XFS_BLOCK_SIZE;
        count = xfs_be16(block + 6);
        minimum = parent_key == NULL ? (level == 0 ? 0 : 2) : maximum / 2;
        if (xfs_be32(block) != tree->magic || xfs_be16(block + 4) != level ||
            count < minimum || count > maximum ||
            xfs_be32(block + 8) != tree->prev[level] ||
            (tree->prev[level] != UINT32_MAX && tree->right[level] != agb))
                errx(1, "invalid free-space tree node %u in AG %u", agb, ag->number);
        tree->prev[level] = agb;
        tree->right[level] = xfs_be32(block + 12);
        nodes->nodes = grow_array(nodes->nodes, &nodes->capacity, nodes->used + 1,
            sizeof(*nodes->nodes));
        nodes->nodes[nodes->used++] = (struct alloc_block){
                .data = block, .agb = agb, .count = count
        };
        tree->nodes_used++;
        keys = block + XFS_ALLOC_HEADER;
        if (level != 0) {
                const unsigned char *children =
                    keys + XFS_ALLOC_NODE_MAX * XFS_ALLOC_RECORD;

                for (unsigned i = 0; i < count; i++)
                        read_tree_block(ag, tree, base, xfs_be32(children + i * 4),
                            level - 1, keys + i * XFS_ALLOC_RECORD);
        } else {
                tree->records = grow_array(tree->records, &tree->records_capacity,
                    first + count + 1, sizeof(*tree->records));
                for (unsigned i = 0; i < count; i++, keys += XFS_ALLOC_RECORD)
                        tree->records[tree->records_used++] = (struct free_range){
                                xfs_be32(keys), xfs_be32(keys + 4)
                        };
        }
        if (parent_key != NULL &&
            (xfs_be32(parent_key) != tree->records[first].start ||
                (tree->magic == XFS_ABTC_MAGIC &&
                    xfs_be32(parent_key + 4) != tree->records[first].blocks)))
                errx(1, "incorrect free-space tree key for block %u in AG %u",
                    agb, ag->number);
}

static void
read_tree(const struct free_ag *ag, struct alloc_tree *tree,
    unsigned char *base, uint32_t root, unsigned depth)
{
        if (depth == 0 || depth > XFS_ALLOC_DEPTH)
                errx(1, "invalid free-space tree depth in AG %u", ag->number);
        tree->depth = depth;
        for (unsigned i = 0; i < depth; i++)
                tree->prev[i] = tree->right[i] = UINT32_MAX;
        read_tree_block(ag, tree, base, root, depth - 1, NULL);
        for (unsigned i = 0; i < depth; i++)
                if (tree->right[i] != UINT32_MAX)
                        errx(1, "invalid free-space sibling chain in AG %u", ag->number);
}

static void
write_leaf(unsigned char *leaf, const struct free_range *ranges, unsigned count)
{
        leaf += XFS_ALLOC_HEADER;
        for (unsigned i = 0; i < count; i++, leaf += XFS_ALLOC_RECORD) {
                store_be32(leaf, ranges[i].start);
                store_be32(leaf + 4, ranges[i].blocks);
        }
}

static struct alloc_block
take_tree_block(struct ag_freelist *fl, unsigned char *base, uint32_t agno)
{
        struct alloc_block node = { 0 };

        if (fl->count == 0)
                errx(1, "AGFL has too few blocks for a free-space tree split in AG %u",
                    agno);
        node.agb = xfs_be32(fl->data + fl->first * 4);
        fl->first = (fl->first + 1) % fl->slots;
        fl->count--;
        node.data = base + (uint64_t)node.agb * XFS_BLOCK_SIZE;
        memset(node.data, 0, XFS_BLOCK_SIZE);
        return node;
}

static void
append_agfl_block(struct ag_freelist *fl, uint32_t block, uint32_t agno)
{
        if (fl->count == fl->slots)
                errx(1, "AGFL has no room for another block in AG %u", agno);
        fl->last = (fl->last + 1) % fl->slots;
        fl->count++;
        store_be32(fl->data + fl->last * 4, block);
}

/*
 * Preserve the number of blocks at each level as far as occupancy allows.
 * A single block ends the tree. At the two-block minimum, keep both
 * blocks if they already exist.
 */
static struct tree_shape
plan_tree(const struct alloc_tree *tree, size_t items, uint32_t agno)
{
        struct tree_shape shape = { 0 };

        for (unsigned level = 0; level < XFS_ALLOC_DEPTH; level++) {
                unsigned max = level == 0 ? XFS_ALLOC_MAX : XFS_ALLOC_NODE_MAX;
                size_t old = tree->levels[level].used;
                size_t blocks = old;

                if (items <= max && (items < max || old < 2)) {
                        blocks = 1;
                } else {
                        size_t low = items / max + (items % max != 0);
                        size_t high = items / (max / 2);

                        if (low < 2)
                                low = 2;
                        if (blocks < low)
                                blocks = low;
                        if (blocks > high)
                                blocks = high;
                }
                shape.blocks[level] = blocks;
                if (blocks > old)
                        shape.new_blocks += (unsigned)(blocks - old);
                if (blocks == 1) {
                        shape.depth = level + 1;
                        return shape;
                }
                items = blocks;
        }
        errx(1, "extent free exceeds supported free-space tree depth in AG %u", agno);
}

static void
write_tree_level(struct alloc_tree *tree, unsigned level, size_t items)
{
        struct alloc_level *nodes = &tree->levels[level];
        unsigned max = level == 0 ? XFS_ALLOC_MAX : XFS_ALLOC_NODE_MAX;
        unsigned min = nodes->used == 1 ? 0 : max / 2;
        size_t used = 0;

        for (size_t i = 0; i < nodes->used; i++) {
                struct alloc_block *node = &nodes->nodes[i];
                size_t remaining = items - used;
                size_t later = nodes->used - i - 1;
                size_t low = remaining > later * max ? remaining - later * max : 0;
                size_t high = remaining - later * min;
                unsigned char *block = node->data;
                size_t count = node->count;

                if (low < min)
                        low = min;
                if (high > max)
                        high = max;
                if (count < low)
                        count = low;
                if (count > high)
                        count = high;

                store_be32(block, tree->magic);
                store_be32(block + 4, (uint32_t)level << 16 | (uint32_t)count);
                store_be32(block + 8, i == 0 ? UINT32_MAX : nodes->nodes[i - 1].agb);
                store_be32(block + 12, later == 0 ? UINT32_MAX : nodes->nodes[i + 1].agb);
                if (level == 0) {
                        node->first_record = used;
                        write_leaf(block, tree->records + used, (unsigned)count);
                } else {
                        struct alloc_block *child = tree->levels[level - 1].nodes + used;
                        unsigned char *key = block + XFS_ALLOC_HEADER;
                        unsigned char *ptr = key + XFS_ALLOC_NODE_MAX * XFS_ALLOC_RECORD;

                        node->first_record = child->first_record;
                        for (size_t j = 0; j < count; j++, key += XFS_ALLOC_RECORD) {
                                struct free_range r = tree->records[child[j].first_record];

                                store_be32(key, r.start);
                                store_be32(key + 4, r.blocks);
                                store_be32(ptr + j * 4, child[j].agb);
                        }
                }
                used += count;
        }
}

static void
update_tree(struct alloc_tree *tree, struct ag_freelist *fl, unsigned char *base,
    size_t count, uint32_t agno)
{
        struct tree_shape shape = plan_tree(tree, count, agno);
        unsigned depth = shape.depth > tree->depth ? shape.depth : tree->depth;

        tree->nodes_used = 0;
        for (unsigned level = 0; level < depth; level++) {
                struct alloc_level *nodes = &tree->levels[level];
                size_t blocks = shape.blocks[level];

                while (nodes->used > blocks)
                        append_agfl_block(fl, nodes->nodes[--nodes->used].agb, agno);
                if (nodes->used < blocks) {
                        nodes->nodes = grow_array(nodes->nodes, &nodes->capacity, blocks,
                            sizeof(*nodes->nodes));
                        while (nodes->used < blocks)
                                nodes->nodes[nodes->used++] = take_tree_block(fl, base, agno);
                }
                tree->nodes_used += blocks;
        }
        tree->depth = shape.depth;
        for (unsigned level = 0; level < tree->depth; level++)
                write_tree_level(tree, level, level == 0 ? count : shape.blocks[level - 1]);
}

static void
free_tree(struct alloc_tree *tree)
{
        for (unsigned level = 0; level < XFS_ALLOC_DEPTH; level++)
                free(tree->levels[level].nodes);
        free(tree->records);
}

static size_t
add_free_range(struct free_range *ranges, size_t count, struct free_range range,
    uint32_t agno)
{
        uint32_t end = range.start + range.blocks;
        size_t pos = 0, first, last;

        while (pos < count && ranges[pos].start < range.start)
                pos++;
        first = last = pos;
        if (pos > 0) {
                struct free_range left = ranges[pos - 1];
                uint32_t left_end = left.start + left.blocks;

                if (left_end > range.start)
                        goto overlap;
                if (left_end == range.start) {
                        first--;
                        range.start = left.start;
                }
        }
        if (pos < count) {
                if (ranges[pos].start < end)
                        goto overlap;
                if (ranges[pos].start == end) {
                        end += ranges[pos].blocks;
                        last++;
                }
        }
        memmove(ranges + first + 1, ranges + last,
            (count - last) * sizeof(*ranges));
        ranges[first] = (struct free_range){ range.start, end - range.start };
        return count - (last - first) + 1;

overlap:
        errx(1, "pending extent overlaps existing free space in AG %u", agno);
}

/*
 * Refill only when a split needs blocks. Take an edge of a previously
 * free range, keeping the extent being recovered available as free space.
 * Removing a whole record can itself remove the need to split.
 */
static unsigned
refill_agfl(struct alloc_tree *bno, const struct alloc_tree *cnt,
    struct ag_freelist *fl, uint32_t pending_start, size_t *count, uint32_t agno)
{
        unsigned moved = 0;

        for (;;) {
                unsigned needed = plan_tree(bno, *count, agno).new_blocks +
                    plan_tree(cnt, *count, agno).new_blocks;
                uint32_t available = 0, start = 0;
                size_t chosen = 0;
                struct free_range *range;

                if (needed <= fl->count)
                        return moved;

                /* A split is possible only when the inserted range stood alone. */
                for (size_t i = 0; i < *count; i++) {
                        struct free_range r = bno->records[i];

                        if (r.start != pending_start && r.blocks > available) {
                                available = r.blocks;
                                chosen = i;
                        }
                }
                if (available == 0)
                        errx(1, "AGFL cannot draw free blocks for a tree split in AG %u",
                            agno);
                needed -= fl->count;
                if (available > needed)
                        available = needed;
                range = &bno->records[chosen];
                start = range->start;
                if (start > pending_start)
                        start += range->blocks - available;
                else
                        range->start += available;
                range->blocks -= available;
                if (range->blocks == 0) {
                        (*count)--;
                        memmove(range, range + 1, (*count - chosen) * sizeof(*range));
                }
                for (uint32_t i = 0; i < available; i++)
                        append_agfl_block(fl, start + i, agno);
                moved += available;
        }
}

static int
by_block(const void *a, const void *b)
{
        uint32_t left = *(const uint32_t *)a, right = *(const uint32_t *)b;

        return (left > right) - (left < right);
}

static int
overlaps_tree(const uint32_t *blocks, size_t count, struct free_range range)
{
        size_t low = 0, high = count;

        while (low < high) {
                size_t mid = low + (high - low) / 2;

                if (blocks[mid] < range.start)
                        low = mid + 1;
                else
                        high = mid;
        }
        return low < count && blocks[low] - range.start < range.blocks;
}

static int
by_start(const void *a, const void *b)
{
        const struct free_range *left = a, *right = b;

        return by_block(&left->start, &right->start);
}

static void
check_free_trees(const struct free_ag *ag, const unsigned char *agf,
    const struct alloc_tree *bno, const struct alloc_tree *cnt, struct free_range pending)
{
        size_t nodes = bno->nodes_used + cnt->nodes_used;
        size_t capacity = 0, count = bno->records_used;
        uint32_t *blocks = grow_array(NULL, &capacity, nodes, sizeof(*blocks));
        uint64_t total = 0;
        uint32_t end = 0;

        size_t at = 0;

        for (unsigned level = 0; level < XFS_ALLOC_DEPTH; level++) {
                const struct alloc_level *bn = &bno->levels[level];
                const struct alloc_level *cn = &cnt->levels[level];

                for (size_t i = 0; i < bn->used; i++)
                        blocks[at++] = bn->nodes[i].agb;
                for (size_t i = 0; i < cn->used; i++)
                        blocks[at++] = cn->nodes[i].agb;
        }
        qsort(blocks, nodes, sizeof(*blocks), by_block);
        if (overlaps_tree(blocks, nodes, pending))
                errx(1, "pending extent overlaps free-space tree blocks in AG %u",
                    ag->number);
        if (count != cnt->records_used)
                errx(1, "free-space trees disagree in AG %u", ag->number);
        for (size_t i = 0; i < count; i++) {
                struct free_range r = bno->records[i];

                if (!free_range_valid(ag, r) || (i != 0 && r.start <= end) ||
                    overlaps_tree(blocks, nodes, r))
                        errx(1, "invalid free-space range in AG %u", ag->number);
                end = r.start + r.blocks;
                total += r.blocks;
        }
        for (size_t i = 0; i < count; i++) {
                const struct free_range *sized = &cnt->records[i];
                const struct free_range *found = bsearch(sized, bno->records,
                    count, sizeof(*found), by_start);

                if (found == NULL || found->blocks != sized->blocks ||
                    (i != 0 && by_length(sized - 1, sized) >= 0))
                        errx(1, "free-space trees disagree in AG %u", ag->number);
        }
        if (total != xfs_be32(agf + 52) ||
            (count == 0 ? 0 : cnt->records[count - 1].blocks) != xfs_be32(agf + 56))
                errx(1, "free-space counters disagree with the trees in AG %u",
                    ag->number);
        free(blocks);
}

static void
update_free_blocks(const struct xfs_replay *rp, unsigned char *image, uint32_t blocks)
{
        uint64_t total = rp->fs_sectors / (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        uint64_t free_blocks = xfs_be64(image + 144);

        if (xfs_lazy_counts(image))
                return;
        if (blocks > total || free_blocks > total - blocks)
                errx(1, "invalid superblock free-block count during extent free");
        free_blocks += blocks;
        store_be32(image + 144, (uint32_t)(free_blocks >> 32));
        store_be32(image + 148, (uint32_t)free_blocks);
}

static unsigned char *
free_group(struct free_ag *ag, unsigned char *image, struct ag_freelist *fl)
{
        const struct xfs_replay *rp = ag->rp;
        unsigned sectors = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        unsigned sector_size = rp->sector_step * XFS_LOG_BASIC;
        unsigned char *base, *agf;
        const unsigned char *agi;
        uint64_t remaining, base_sector;

        ag->base = (uint64_t)ag->number * rp->ag_blocks;
        base_sector = ag->base * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        if (base_sector < rp->log_sector + rp->log_sectors &&
            base_sector + 4 * rp->sector_step > rp->log_sector)
                errx(1, "AG %u headers overlap the internal log", ag->number);
        remaining = rp->fs_sectors / (XFS_BLOCK_SIZE / XFS_LOG_BASIC) - ag->base;
        ag->blocks = remaining < rp->ag_blocks ? (uint32_t)remaining : rp->ag_blocks;
        base = image + ag->base * XFS_BLOCK_SIZE;
        agf = base + sector_size;
        if ((uint64_t)ag->blocks * sectors < 4 * rp->sector_step)
                errx(1, "truncated headers in AG %u", ag->number);
        agi = agf + sector_size;
        fl->data = agf + 2 * sector_size;
        if (xfs_be32(agf) != XFS_AGF_MAGIC || xfs_be32(agf + 4) != 1 ||
            xfs_be32(agf + 8) != ag->number || xfs_be32(agf + 12) != ag->blocks ||
            xfs_be32(agi) != XFS_AGI_MAGIC || xfs_be32(agi + 4) != 1 ||
            xfs_be32(agi + 8) != ag->number || xfs_be32(agi + 12) != ag->blocks)
                errx(1, "invalid allocation group headers during extent free in AG %u",
                    ag->number);
        reserve_block(ag, xfs_be32(agi + 20));

        fl->first = xfs_be32(agf + 40);
        fl->last = xfs_be32(agf + 44);
        fl->count = xfs_be32(agf + 48);
        if (fl->first >= fl->slots || fl->last >= fl->slots || fl->count > fl->slots ||
            (fl->first + fl->count + fl->slots - 1) % fl->slots != fl->last)
                errx(1, "invalid AGFL bounds in AG %u", ag->number);
        for (unsigned i = 0; i < fl->count; i++)
                reserve_block(ag, xfs_be32(fl->data + ((fl->first + i) % fl->slots) * 4));
        return base;
}

void
xfs_check_claim(unsigned char *map, uint32_t limit, uint32_t agno,
    uint32_t first, uint32_t count)
{
        if (first >= limit || count > limit - first)
                errx(1, "invalid block range %u+%u in AG %u", first, count, agno);
        for (uint32_t b = first; b - first < count; b++) {
                unsigned char mask = (unsigned char)(1u << (b % 8));

                if (map[b / 8] & mask)
                        errx(1, "block %u claimed twice in AG %u", b, agno);
                map[b / 8] |= mask;
        }
}

uint64_t
xfs_check_free_group(const struct xfs_replay *rp, unsigned char *image,
    uint32_t agno, unsigned char *map)
{
        struct free_ag ag = { .rp = rp, .number = agno };
        struct ag_freelist fl = { .slots = rp->sector_step * XFS_LOG_BASIC / 4 };
        struct alloc_tree bno = { .magic = XFS_ABTB_MAGIC };
        struct alloc_tree cnt = { .magic = XFS_ABTC_MAGIC };
        unsigned char *base = free_group(&ag, image, &fl);
        const unsigned char *agf = base + 4 * fl.slots;
        const struct alloc_tree *trees[] = { &bno, &cnt };
        uint64_t total;

        read_tree(&ag, &bno, base, xfs_be32(agf + 16), xfs_be32(agf + 28));
        read_tree(&ag, &cnt, base, xfs_be32(agf + 20), xfs_be32(agf + 32));
        check_free_trees(&ag, agf, &bno, &cnt, (struct free_range){ 0, 0 });
        if (bno.nodes_used + cnt.nodes_used - 2 != xfs_be32(agf + 60))
                errx(1, "incorrect free-space tree block count in AG %u", agno);
        for (unsigned t = 0; t < 2; t++)
                for (unsigned level = 0; level < trees[t]->depth; level++) {
                        const struct alloc_level *nodes = &trees[t]->levels[level];

                        for (size_t i = 0; i < nodes->used; i++)
                                xfs_check_claim(map, ag.blocks, agno, nodes->nodes[i].agb, 1);
                }
        /* Entry zero is the inode-tree root, checked by the inode walker. */
        for (unsigned i = 1; i < ag.reserve_count; i++)
                xfs_check_claim(map, ag.blocks, agno, ag.reserved[i], 1);
        for (size_t i = 0; i < bno.records_used; i++)
                xfs_check_claim(map, ag.blocks, agno, bno.records[i].start,
                    bno.records[i].blocks);
        total = (uint64_t)xfs_be32(agf + 52) + fl.count + xfs_be32(agf + 60);
        free_tree(&bno);
        free_tree(&cnt);
        return total;
}

void
xfs_replay_free_extent(const struct xfs_replay *rp, unsigned char *image,
    uint64_t fsb, uint32_t blocks)
{
        struct free_ag ag = { .rp = rp, .number = (uint32_t)(fsb >> rp->ag_shift) };
        struct free_range range = { (uint32_t)(fsb & ((UINT64_C(1) << rp->ag_shift) - 1)),
            blocks };
        struct alloc_tree bno = { .magic = XFS_ABTB_MAGIC };
        struct alloc_tree cnt = { .magic = XFS_ABTC_MAGIC };
        unsigned sector_size = rp->sector_step * XFS_LOG_BASIC;
        unsigned char *base, *agf;
        struct ag_freelist fl = { .slots = sector_size / 4 };
        unsigned refilled;
        size_t count, old_tree_blocks, new_tree_blocks;

        base = free_group(&ag, image, &fl);
        agf = base + sector_size;
        if (!free_range_valid(&ag, range))
                errx(1, "pending extent touches reserved space in AG %u", ag.number);

        read_tree(&ag, &bno, base, xfs_be32(agf + 16), xfs_be32(agf + 28));
        read_tree(&ag, &cnt, base, xfs_be32(agf + 20), xfs_be32(agf + 32));
        check_free_trees(&ag, agf, &bno, &cnt, range);
        count = add_free_range(bno.records, bno.records_used, range, ag.number);
        refilled = refill_agfl(&bno, &cnt, &fl, range.start, &count, ag.number);
        memcpy(cnt.records, bno.records, count * sizeof(*bno.records));
        qsort(cnt.records, count, sizeof(*cnt.records), by_length);
        update_free_blocks(rp, image, blocks);
        old_tree_blocks = bno.nodes_used + cnt.nodes_used - 2;
        update_tree(&bno, &fl, base, count, ag.number);
        update_tree(&cnt, &fl, base, count, ag.number);
        new_tree_blocks = bno.nodes_used + cnt.nodes_used - 2;
        store_be32(agf + 16, bno.levels[bno.depth - 1].nodes[0].agb);
        store_be32(agf + 20, cnt.levels[cnt.depth - 1].nodes[0].agb);
        store_be32(agf + 28, bno.depth);
        store_be32(agf + 32, cnt.depth);
        store_be32(agf + 40, fl.first);
        store_be32(agf + 44, fl.last);
        store_be32(agf + 48, fl.count);
        store_be32(agf + 52, xfs_be32(agf + 52) + blocks - refilled);
        store_be32(agf + 56, cnt.records[count - 1].blocks);
        if (new_tree_blocks != old_tree_blocks)
                store_be32(agf + 60, (uint32_t)new_tree_blocks);
        free_tree(&bno);
        free_tree(&cnt);
}
