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
#define XFS_SB_MOREBITS     0x8000u
#define XFS_SB_LAZY_COUNTS  0x0002u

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
        unsigned char *data, *parent_key;
        uint32_t agb;
        unsigned level, count;
        size_t first_record;
};

struct alloc_tree {
        struct alloc_block *nodes;
        size_t nodes_used, nodes_capacity, leaves;
        struct free_range *records;
        size_t records_used, records_capacity;
        uint32_t prev[XFS_ALLOC_DEPTH], right[XFS_ALLOC_DEPTH];
        uint32_t magic;
};

static void
store_be32(unsigned char *p, uint32_t value)
{
        if (xfs_be32(p) == value)
                return;
        p[0] = (unsigned char)(value >> 24);
        p[1] = (unsigned char)(value >> 16);
        p[2] = (unsigned char)(value >> 8);
        p[3] = (unsigned char)value;
}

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
        tree->nodes = grow_array(tree->nodes, &tree->nodes_capacity,
            tree->nodes_used + 1, sizeof(*tree->nodes));
        tree->nodes[tree->nodes_used++] = (struct alloc_block){
                .data = block, .parent_key = parent_key, .agb = agb,
                .level = level, .count = count
        };
        keys = block + XFS_ALLOC_HEADER;
        if (level != 0) {
                const unsigned char *children =
                    keys + XFS_ALLOC_NODE_MAX * XFS_ALLOC_RECORD;

                for (unsigned i = 0; i < count; i++)
                        read_tree_block(ag, tree, base, xfs_be32(children + i * 4),
                            level - 1, keys + i * XFS_ALLOC_RECORD);
        } else {
                tree->leaves++;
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
        if (xfs_be16(leaf + 6) != count) {
                leaf[6] = (unsigned char)(count >> 8);
                leaf[7] = (unsigned char)count;
        }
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
release_tree_block(struct ag_freelist *fl, uint32_t block, uint32_t agno)
{
        if (fl->count == fl->slots)
                errx(1, "AGFL has no room for a released free-space tree block in AG %u",
                    agno);
        fl->last = (fl->last + 1) % fl->slots;
        fl->count++;
        store_be32(fl->data + fl->last * 4, block);
}

static void
write_block_header(struct alloc_block *node, uint32_t magic, uint32_t left,
    uint32_t right)
{
        store_be32(node->data, magic);
        store_be32(node->data + 4, (uint32_t)node->level << 16 | node->count);
        store_be32(node->data + 8, left);
        store_be32(node->data + 12, right);
}

/* Change the leaf count of a tree whose leaves are children of its root. */
static void
resize_tree(struct alloc_tree *tree, struct ag_freelist *fl, unsigned char *base,
    size_t count, uint32_t agno)
{
        int grow = count > tree->leaves * XFS_ALLOC_MAX;
        struct alloc_block *root = &tree->nodes[0];

        if (root->level > 1 || (grow && tree->leaves == XFS_ALLOC_NODE_MAX))
                errx(1, "extent free requires resizing an internal free-space tree level in AG %u",
                    agno);
        if (grow) {
                struct alloc_block right = take_tree_block(fl, base, agno);

                tree->nodes = grow_array(tree->nodes, &tree->nodes_capacity,
                    tree->leaves + 2, sizeof(*tree->nodes));
                root = &tree->nodes[0];
                if (root->level == 0) {
                        tree->nodes[1] = *root;
                        *root = take_tree_block(fl, base, agno);
                        root->level = 1;
                }
                tree->nodes[++tree->leaves] = right;
        } else {
                release_tree_block(fl, tree->nodes[tree->leaves].agb, agno);
                if (--tree->leaves == 1) {
                        release_tree_block(fl, root->agb, agno);
                        *root = tree->nodes[1];
                        root->parent_key = NULL;
                }
        }

        tree->nodes_used = root->level == 0 ? 1 : tree->leaves + 1;
        if (root->level != 0) {
                unsigned char *keys = root->data + XFS_ALLOC_HEADER;
                unsigned char *pointers = keys + XFS_ALLOC_NODE_MAX * XFS_ALLOC_RECORD;

                root->count = (unsigned)tree->leaves;
                for (size_t i = 1; i < tree->nodes_used; i++) {
                        struct alloc_block *leaf = &tree->nodes[i];
                        uint32_t left = i == 1 ? UINT32_MAX : tree->nodes[i - 1].agb;
                        uint32_t right = i + 1 == tree->nodes_used ?
                            UINT32_MAX : tree->nodes[i + 1].agb;

                        leaf->parent_key = keys + (i - 1) * XFS_ALLOC_RECORD;
                        store_be32(pointers + (i - 1) * 4, leaf->agb);
                        write_block_header(leaf, tree->magic, left, right);
                }
        }
        write_block_header(root, tree->magic, UINT32_MAX, UINT32_MAX);
}

static void
write_tree(struct alloc_tree *tree, const struct free_range *ranges, size_t count,
    uint32_t agno)
{
        unsigned minimum = tree->nodes_used == 1 ? 0 : XFS_ALLOC_MAX / 2;
        size_t leaves = tree->leaves, used = 0;

        if (count > leaves * XFS_ALLOC_MAX || count < leaves * minimum)
                errx(1, "extent free exceeds free-space tree leaf capacity in AG %u", agno);
        for (size_t i = 0; i < tree->nodes_used; i++) {
                struct alloc_block *node = &tree->nodes[i];
                size_t remaining, low, high, fit;

                if (node->level != 0)
                        continue;
                leaves--;
                remaining = count - used;
                low = remaining > leaves * XFS_ALLOC_MAX ?
                    remaining - leaves * XFS_ALLOC_MAX : 0;
                if (low < minimum)
                        low = minimum;
                high = remaining - leaves * minimum;
                if (high > XFS_ALLOC_MAX)
                        high = XFS_ALLOC_MAX;
                fit = node->count;
                if (fit < low)
                        fit = low;
                if (fit > high)
                        fit = high;
                node->first_record = used;
                write_leaf(node->data, ranges + used, (unsigned)fit);
                used += fit;
        }
        for (size_t i = 1; i < tree->nodes_used; i++) {
                struct alloc_block *node = &tree->nodes[i];
                /* In preorder, each first child is the next collected block. */
                size_t first = tree->nodes[i + node->level].first_record;

                store_be32(node->parent_key, ranges[first].start);
                store_be32(node->parent_key + 4, ranges[first].blocks);
        }
}

static void
update_tree(struct alloc_tree *tree, struct ag_freelist *fl, unsigned char *base,
    size_t count, uint32_t agno)
{
        unsigned minimum = tree->nodes_used == 1 ? 0 : XFS_ALLOC_MAX / 2;

        if (count > tree->leaves * XFS_ALLOC_MAX || count < tree->leaves * minimum)
                resize_tree(tree, fl, base, count, agno);
        write_tree(tree, tree->records, count, agno);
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

        for (size_t i = 0; i < bno->nodes_used; i++)
                blocks[i] = bno->nodes[i].agb;
        for (size_t i = 0; i < cnt->nodes_used; i++)
                blocks[i + bno->nodes_used] = cnt->nodes[i].agb;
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

        if ((xfs_be16(image + 100) & XFS_SB_MOREBITS) != 0 &&
            ((xfs_be32(image + 200) | xfs_be32(image + 204)) & XFS_SB_LAZY_COUNTS))
                return;
        if (blocks > total || free_blocks > total - blocks)
                errx(1, "invalid superblock free-block count during extent free");
        free_blocks += blocks;
        store_be32(image + 144, (uint32_t)(free_blocks >> 32));
        store_be32(image + 148, (uint32_t)free_blocks);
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
        const unsigned char *agi;
        struct ag_freelist fl = { .slots = sector_size / 4 };
        uint64_t remaining, base_sector;
        size_t count, old_tree_blocks, new_tree_blocks;

        /* The log scanner has checked the extent against the image geometry. */
        ag.base = (uint64_t)ag.number * rp->ag_blocks;
        base_sector = ag.base * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        if (base_sector < rp->log_sector + rp->log_sectors &&
            base_sector + 4 * rp->sector_step > rp->log_sector)
                errx(1, "AG %u headers overlap the internal log", ag.number);
        remaining = rp->fs_sectors / (XFS_BLOCK_SIZE / XFS_LOG_BASIC) - ag.base;
        ag.blocks = remaining < rp->ag_blocks ? (uint32_t)remaining : rp->ag_blocks;
        base = image + ag.base * XFS_BLOCK_SIZE;
        agf = base + sector_size;
        agi = agf + sector_size;
        fl.data = agf + 2 * sector_size;
        if (xfs_be32(agf) != XFS_AGF_MAGIC || xfs_be32(agf + 4) != 1 ||
            xfs_be32(agf + 8) != ag.number || xfs_be32(agf + 12) != ag.blocks ||
            xfs_be32(agi) != XFS_AGI_MAGIC || xfs_be32(agi + 4) != 1 ||
            xfs_be32(agi + 8) != ag.number || xfs_be32(agi + 12) != ag.blocks)
                errx(1, "invalid allocation group headers during extent free in AG %u",
                    ag.number);
        reserve_block(&ag, xfs_be32(agi + 20));

        fl.first = xfs_be32(agf + 40);
        fl.last = xfs_be32(agf + 44);
        fl.count = xfs_be32(agf + 48);
        if (fl.first >= fl.slots || fl.last >= fl.slots || fl.count > fl.slots ||
            (fl.first + fl.count + fl.slots - 1) % fl.slots != fl.last)
                errx(1, "invalid AGFL bounds in AG %u", ag.number);
        for (unsigned i = 0; i < fl.count; i++)
                reserve_block(&ag, xfs_be32(fl.data + ((fl.first + i) % fl.slots) * 4));
        if (!free_range_valid(&ag, range))
                errx(1, "pending extent touches reserved space in AG %u", ag.number);

        read_tree(&ag, &bno, base, xfs_be32(agf + 16), xfs_be32(agf + 28));
        read_tree(&ag, &cnt, base, xfs_be32(agf + 20), xfs_be32(agf + 32));
        check_free_trees(&ag, agf, &bno, &cnt, range);
        count = add_free_range(bno.records, bno.records_used, range, ag.number);
        memcpy(cnt.records, bno.records, count * sizeof(*bno.records));
        qsort(cnt.records, count, sizeof(*cnt.records), by_length);
        update_free_blocks(rp, image, blocks);
        old_tree_blocks = bno.nodes_used + cnt.nodes_used - 2;
        update_tree(&bno, &fl, base, count, ag.number);
        update_tree(&cnt, &fl, base, count, ag.number);
        new_tree_blocks = bno.nodes_used + cnt.nodes_used - 2;
        store_be32(agf + 16, bno.nodes[0].agb);
        store_be32(agf + 20, cnt.nodes[0].agb);
        store_be32(agf + 28, bno.nodes[0].level + 1);
        store_be32(agf + 32, cnt.nodes[0].level + 1);
        store_be32(agf + 40, fl.first);
        store_be32(agf + 44, fl.last);
        store_be32(agf + 48, fl.count);
        store_be32(agf + 52, xfs_be32(agf + 52) + blocks);
        store_be32(agf + 56, cnt.records[count - 1].blocks);
        if (new_tree_blocks != old_tree_blocks)
                store_be32(agf + 60, (uint32_t)new_tree_blocks);
        free(bno.nodes);
        free(bno.records);
        free(cnt.nodes);
        free(cnt.records);
}
