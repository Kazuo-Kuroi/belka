/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-08
 * SPDX-License-Identifier: MIT
 */

/* Cross-check native allocation and inode ownership after journal verification. */
#include <err.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xfs-log-replay.h"
#include "xfs-native-check.h"

#define INODE_BYTES 256
#define INODES_PER_BLOCK (XFS_BLOCK_SIZE / INODE_BYTES)
#define INOBT_DEPTH 8

struct allocation_group {
        unsigned char *space;
        uint32_t length;
};

struct inode_scan {
        struct native_catalog *catalog;
        const unsigned char *base;
        unsigned char *space;
        uint64_t ino_base, next_ino;
        uint64_t inodes, free_inodes;
        uint32_t agno, blocks, align;
        uint32_t prev[INOBT_DEPTH], next[INOBT_DEPTH];

};

void *
xfs_check_grow(void *p, size_t *capacity, size_t width)
{
        size_t n = *capacity == 0 ? 32 : *capacity * 2;

        if (n <= *capacity || n > SIZE_MAX / width)
                errx(1, "native metadata is too large to check");
        p = realloc(p, n * width);
        if (p == NULL)
                err(1, "allocate native metadata");
        *capacity = n;
        return p;
}

static void
record_inode(struct native_catalog *catalog, const unsigned char *p, uint64_t ino)
{
        /* The allocation groups and inode trees are scanned in inode order. */
        if (catalog->count == catalog->capacity)
                catalog->files = xfs_check_grow(catalog->files, &catalog->capacity,
                    sizeof(*catalog->files));
        catalog->files[catalog->count++] = (struct native_file){ .inode = p, .ino = ino };
}

static void
check_chunk(struct inode_scan *s, const unsigned char *rec)
{
        uint32_t start = xfs_be32(rec), block = start / INODES_PER_BLOCK;
        uint64_t free = xfs_be64(rec + 8);
        unsigned free_count = 0;
        const unsigned char *p;

        if (start % INODES_PER_BLOCK != 0 || block % s->align != 0 || start < s->next_ino)
                errx(1, "misaligned or unordered inode chunk in AG %u", s->agno);
        xfs_check_claim(s->space, s->blocks, s->agno, block, 64 / INODES_PER_BLOCK);
        s->next_ino = (uint64_t)start + 64;
        p = s->base + (uint64_t)block * XFS_BLOCK_SIZE;
        for (unsigned i = 0; i < 64; i++, p += INODE_BYTES) {
                unsigned mode = xfs_be16(p + 2);
                int available = (free >> i) & 1;
                uint64_t ino = s->ino_base + start + i;

                if (xfs_be16(p) != XFS_INODE_MAGIC || p[4] != 2 ||
                    available != (mode == 0) || xfs_be32(p + XFS_DINODE_CORE) != UINT32_MAX ||
                    (!available && (xfs_be32(p + 16) == 0 || p[5] > 4)))
                        errx(1, "invalid inode %" PRIu64 " in inode chunk", ino);
                if (!available)
                        record_inode(s->catalog, p, ino);
                free_count += (unsigned)available;
        }
        if (xfs_be32(rec + 4) != free_count)
                errx(1, "incorrect inode chunk free count in AG %u", s->agno);
        s->inodes += 64;
        s->free_inodes += free_count;
}

static uint32_t
check_inode_tree(struct inode_scan *s, uint32_t block, unsigned level, int root)
{
        unsigned capacity = (XFS_BLOCK_SIZE - 16) / (level == 0 ? 16 : 8);
        const unsigned char *p, *keys;
        unsigned count;

        xfs_check_claim(s->space, s->blocks, s->agno, block, 1);
        p = s->base + (uint64_t)block * XFS_BLOCK_SIZE;
        keys = p + 16;
        count = xfs_be16(p + 6);
        if (xfs_be32(p) != XFS_IBT_MAGIC || xfs_be16(p + 4) != level ||
            count > capacity || (count == 0 && (!root || level != 0)) ||
            (root && level != 0 && count < 2) ||
            xfs_be32(p + 8) != s->prev[level] ||
            (s->prev[level] != UINT32_MAX && s->next[level] != block))
                errx(1, "invalid inode tree block %u in AG %u", block, s->agno);
        s->prev[level] = block;
        s->next[level] = xfs_be32(p + 12);
        for (unsigned i = 0; i < count; i++) {
                if (level == 0) {
                        check_chunk(s, keys + i * 16);
                } else {
                        uint32_t child = xfs_be32(keys + (capacity + i) * 4);
                        uint32_t first = check_inode_tree(s, child, level - 1, 0);

                        if (first != xfs_be32(keys + i * 4))
                                errx(1, "invalid inode tree key in AG %u", s->agno);
                }
        }
        return xfs_be32(keys);
}

static void
check_inode_group(struct inode_scan *s, unsigned sector)
{
        const unsigned char *agi = s->base + 2 * sector;
        unsigned depth = xfs_be32(agi + 24);

        if (depth == 0 || depth > INOBT_DEPTH)
                errx(1, "invalid inode tree depth in AG %u", s->agno);
        for (unsigned i = 0; i < XFS_AGI_BUCKETS; i++)
                if (xfs_be32(agi + XFS_AGI_UNLINK + i * 4) != UINT32_MAX)
                        errx(1, "clean journal has unlinked inodes in AG %u", s->agno);
        for (unsigned i = 0; i < depth; i++)
                s->prev[i] = s->next[i] = UINT32_MAX;
        check_inode_tree(s, xfs_be32(agi + 20), depth - 1, 1);
        for (unsigned i = 0; i < depth; i++)
                if (s->next[i] != UINT32_MAX)
                        errx(1, "invalid inode tree sibling chain in AG %u", s->agno);
        if (s->inodes != xfs_be32(agi + 16) || s->free_inodes != xfs_be32(agi + 28))
                errx(1, "incorrect inode counters in AG %u", s->agno);
}

struct ownership {
        const struct xfs_replay *rp;
        const unsigned char *image;
        struct allocation_group *groups;
        struct native_dir_block *dir;
        size_t count, capacity;
        int directory;
};

static void
claim_fork(void *arg, uint64_t fsb, uint32_t count, uint64_t logical,
    enum xfs_fork_block kind)
{
        struct ownership *o = arg;
        const struct xfs_replay *rp = o->rp;
        uint32_t agno = (uint32_t)(fsb >> rp->ag_shift);
        uint32_t agb = (uint32_t)(fsb & ((UINT64_C(1) << rp->ag_shift) - 1));
        struct allocation_group *ag = &o->groups[agno];

        xfs_check_claim(ag->space, ag->length, agno, agb, count);
        if (!o->directory || kind == XFS_FORK_METADATA)
                return;
        if (kind == XFS_FORK_UNWRITTEN)
                errx(1, "unwritten directory extent");
        const unsigned char *data = o->image +
            ((uint64_t)agno * rp->ag_blocks + agb) * XFS_BLOCK_SIZE;

        for (uint32_t i = 0; i < count; i++) {
                if (o->count == o->capacity)
                        o->dir = xfs_check_grow(o->dir, &o->capacity, sizeof(*o->dir));
                o->dir[o->count++] = (struct native_dir_block){
                        .data = data + (uint64_t)i * XFS_BLOCK_SIZE,
                        .logical = logical + i
                };
        }
}

static void
check_ownership(const struct xfs_replay *rp, const unsigned char *image,
    struct allocation_group *groups, struct native_catalog *catalog)
{
        struct ownership o = { .rp = rp, .image = image, .groups = groups };

        for (size_t i = 0; i < catalog->count; i++) {
                struct native_file *file = &catalog->files[i];

                o.count = 0;
                o.directory = native_type(file) == NATIVE_DIR_TYPE;
                xfs_walk_inode_forks(rp, image, file->inode, claim_fork, &o);
                if (o.directory)
                        xfs_check_directory(catalog, file, o.dir, o.count);
        }
        free(o.dir);
        for (uint32_t g = 0; g < rp->ag_count; g++) {
                const struct allocation_group *ag = &groups[g];

                for (uint32_t b = 0; b < ag->length; b++)
                        if ((ag->space[b / 8] & (1u << (b % 8))) == 0)
                                errx(1, "block %u has no owner in AG %u", b, g);
                free(groups[g].space);
        }
        free(groups);
        xfs_check_connectivity(catalog);
}

void
xfs_check_native(const struct xfs_replay *rp, unsigned char *image)
{
        const unsigned basic = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        const unsigned sector = rp->sector_step * XFS_LOG_BASIC;
        const unsigned header_blocks = (4 * sector + XFS_BLOCK_SIZE - 1) / XFS_BLOCK_SIZE;
        const uint64_t blocks = rp->fs_sectors / basic;
        const uint64_t log = rp->log_sector / basic;
        const uint32_t align = xfs_be32(image + 180);
        uint64_t inodes = 0, free_inodes = 0, free_blocks = 0;
        struct allocation_group *groups = calloc(rp->ag_count, sizeof(*groups));
        struct native_catalog catalog = {
                .root = xfs_be64(image + 56),
                .internal = { xfs_be64(image + 64), xfs_be64(image + 72),
                    xfs_be64(image + 160), xfs_be64(image + 168) },
                .ftype = ((xfs_be32(image + 200) | xfs_be32(image + 204)) & XFS_V4_FTYPE) != 0
        };

        if (groups == NULL)
                err(1, "allocate native allocation groups");

        for (uint32_t ag = 0; ag < rp->ag_count; ag++) {
                uint64_t first = (uint64_t)ag * rp->ag_blocks;
                uint32_t length = blocks - first < rp->ag_blocks ?
                    (uint32_t)(blocks - first) : rp->ag_blocks;
                struct inode_scan s = {
                        .base = image + first * XFS_BLOCK_SIZE, .agno = ag,
                        .blocks = length, .align = align == 0 ? 1 : align, .catalog = &catalog,
                        .ino_base = (uint64_t)ag << (rp->ag_shift + rp->inop_shift)
                };

                s.space = calloc((length + UINT64_C(7)) / 8, 1);
                if (s.space == NULL)
                        err(1, "allocate block map for AG %u", ag);
                xfs_check_claim(s.space, length, ag, 0, header_blocks);
                if (log >= first && log - first < length)
                        xfs_check_claim(s.space, length, ag, (uint32_t)(log - first),
                            (uint32_t)(rp->log_sectors / basic));
                free_blocks += xfs_check_free_group(rp, image, ag, s.space);
                check_inode_group(&s, sector);
                groups[ag] = (struct allocation_group){ s.space, length };
                inodes += s.inodes;
                free_inodes += s.free_inodes;
        }
        if (!xfs_lazy_counts(image) && (inodes != xfs_be64(image + 128) ||
            free_inodes != xfs_be64(image + 136) || free_blocks != xfs_be64(image + 144)))
                errx(1, "superblock counters disagree with allocation groups");
        check_ownership(rp, image, groups, &catalog);
        free(catalog.files);
        printf("native allocation: groups=%u inodes=%" PRIu64 " free-inodes=%" PRIu64
            " free-blocks=%" PRIu64 "\n", rp->ag_count, inodes, free_inodes, free_blocks);
}
