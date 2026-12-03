/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* Complete an extent free when both V4 free-space trees are root leaves. */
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
#define XFS_SB_MOREBITS     0x8000u
#define XFS_SB_LAZY_COUNTS  0x0002u

struct free_range {
        uint32_t start, blocks;
};

struct free_ag {
        const struct xfs_replay *rp;
        uint64_t base;
        uint32_t number, blocks;
        uint32_t reserved[XFS_BLOCK_SIZE / 4 + 3];
        unsigned reserve_count;
};

static void
store_be32(unsigned char *p, uint32_t value)
{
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

static void
check_leaf(const unsigned char *leaf, unsigned magic, unsigned count, uint32_t agno)
{
        if (xfs_be32(leaf) != magic || xfs_be16(leaf + 4) != 0 ||
            xfs_be16(leaf + 6) != count || count > XFS_ALLOC_MAX ||
            xfs_be32(leaf + 8) != UINT32_MAX || xfs_be32(leaf + 12) != UINT32_MAX)
                errx(1, "invalid free-space root leaf in AG %u", agno);
}

static void
write_leaf(unsigned char *leaf, const struct free_range *ranges, unsigned count)
{
        leaf[6] = (unsigned char)(count >> 8);
        leaf[7] = (unsigned char)count;
        leaf += XFS_ALLOC_HEADER;
        for (unsigned i = 0; i < count; i++, leaf += XFS_ALLOC_RECORD) {
                store_be32(leaf, ranges[i].start);
                store_be32(leaf + 4, ranges[i].blocks);
        }
}

static void
check_free_trees(const struct free_ag *ag, const unsigned char *agf,
    const unsigned char *bno, const unsigned char *cnt,
    struct free_range *ranges, struct free_range *sorted, unsigned count)
{
        uint64_t total = 0;
        uint32_t end = 0;

        check_leaf(bno, XFS_ABTB_MAGIC, count, ag->number);
        check_leaf(cnt, XFS_ABTC_MAGIC, count, ag->number);
        bno += XFS_ALLOC_HEADER;
        cnt += XFS_ALLOC_HEADER;
        for (unsigned i = 0; i < count; i++, bno += XFS_ALLOC_RECORD) {
                struct free_range r = { xfs_be32(bno), xfs_be32(bno + 4) };

                if (!free_range_valid(ag, r) || (i != 0 && r.start <= end))
                        errx(1, "invalid free-space range in AG %u", ag->number);
                end = r.start + r.blocks;
                total += r.blocks;
                ranges[i] = sorted[i] = r;
        }
        qsort(sorted, count, sizeof(*sorted), by_length);
        for (unsigned i = 0; i < count; i++, cnt += XFS_ALLOC_RECORD)
                if (xfs_be32(cnt) != sorted[i].start ||
                    xfs_be32(cnt + 4) != sorted[i].blocks)
                        errx(1, "free-space trees disagree in AG %u", ag->number);
        if (total != xfs_be32(agf + 52) ||
            (count != 0 ? sorted[count - 1].blocks : 0) != xfs_be32(agf + 56))
                errx(1, "free-space counters disagree with the trees in AG %u",
                    ag->number);
}

static unsigned
add_free_range(struct free_range *ranges, unsigned count, struct free_range range,
    uint32_t agno)
{
        uint32_t end = range.start + range.blocks;
        unsigned pos = 0, first, last;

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
        if (first == last && count == XFS_ALLOC_MAX)
                errx(1, "extent free would split free-space leaves in AG %u", agno);
        memmove(ranges + first + 1, ranges + last,
            (count - last) * sizeof(*ranges));
        ranges[first] = (struct free_range){ range.start, end - range.start };
        return count - (last - first) + 1;

overlap:
        errx(1, "pending extent overlaps existing free space in AG %u", agno);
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
        struct free_range ranges[XFS_ALLOC_MAX], sorted[XFS_ALLOC_MAX];
        unsigned sector_size = rp->sector_step * XFS_LOG_BASIC;
        unsigned slots = sector_size / 4;
        unsigned char *base, *agf, *bno, *cnt;
        const unsigned char *agi, *agfl;
        uint64_t remaining, base_sector;
        uint32_t bno_root, cnt_root, fl_first, fl_last, fl_count;
        unsigned count;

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
        agfl = agi + sector_size;
        if (xfs_be32(agf) != XFS_AGF_MAGIC || xfs_be32(agf + 4) != 1 ||
            xfs_be32(agf + 8) != ag.number || xfs_be32(agf + 12) != ag.blocks ||
            xfs_be32(agi) != XFS_AGI_MAGIC || xfs_be32(agi + 4) != 1 ||
            xfs_be32(agi + 8) != ag.number || xfs_be32(agi + 12) != ag.blocks)
                errx(1, "invalid allocation group headers during extent free in AG %u",
                    ag.number);
        if (xfs_be32(agf + 28) != 1 || xfs_be32(agf + 32) != 1)
                errx(1, "extent free requires single-level free-space trees in AG %u",
                    ag.number);
        bno_root = xfs_be32(agf + 16);
        cnt_root = xfs_be32(agf + 20);
        reserve_block(&ag, bno_root);
        reserve_block(&ag, cnt_root);
        reserve_block(&ag, xfs_be32(agi + 20));

        fl_first = xfs_be32(agf + 40);
        fl_last = xfs_be32(agf + 44);
        fl_count = xfs_be32(agf + 48);
        if (fl_first >= slots || fl_last >= slots || fl_count > slots ||
            (fl_first + fl_count + slots - 1) % slots != fl_last)
                errx(1, "invalid AGFL bounds in AG %u", ag.number);
        for (uint32_t i = 0; i < fl_count; i++)
                reserve_block(&ag, xfs_be32(agfl + ((fl_first + i) % slots) * 4));
        if (!free_range_valid(&ag, range))
                errx(1, "pending extent touches reserved space in AG %u", ag.number);

        bno = base + (uint64_t)bno_root * XFS_BLOCK_SIZE;
        cnt = base + (uint64_t)cnt_root * XFS_BLOCK_SIZE;
        count = xfs_be16(bno + 6);
        check_free_trees(&ag, agf, bno, cnt, ranges, sorted, count);
        count = add_free_range(ranges, count, range, ag.number);
        memcpy(sorted, ranges, count * sizeof(*ranges));
        qsort(sorted, count, sizeof(*sorted), by_length);
        update_free_blocks(rp, image, blocks);
        write_leaf(bno, ranges, count);
        write_leaf(cnt, sorted, count);
        store_be32(agf + 52, xfs_be32(agf + 52) + blocks);
        store_be32(agf + 56, sorted[count - 1].blocks);
}
