/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */
#ifndef XFS_LOG_REPLAY_H
#define XFS_LOG_REPLAY_H

#include <stddef.h>
#include <stdint.h>

#include "fs/xfs/xfs_format.h"

static inline void
store_be32(unsigned char *p, uint32_t value)
{
        if (xfs_be32(p) == value)
                return;
        p[0] = (unsigned char)(value >> 24);
        p[1] = (unsigned char)(value >> 16);
        p[2] = (unsigned char)(value >> 8);
        p[3] = (unsigned char)value;
}

static inline int
xfs_lazy_counts(const unsigned char *image)
{
        return (xfs_be16(image + 100) & XFS_V4_MOREBITS) != 0 &&
            ((xfs_be32(image + 200) | xfs_be32(image + 204)) & 2u) != 0;
}

struct xfs_log_region {
        struct xfs_log_region *next;
        unsigned char *bytes;
        size_t length;
};

struct xfs_replay_tx;

struct xfs_replay {
        struct xfs_replay_tx *committed;
        uint64_t fs_sectors, log_sector, log_sectors;
        uint32_t ag_blocks, ag_count;
        unsigned sector_step, inode_size, ag_shift, inop_shift;
};

void xfs_replay_commit(struct xfs_replay *, uint32_t,
    const struct xfs_log_region *);
void xfs_replay_apply(struct xfs_replay *, unsigned char *);
void xfs_replay_free_extent(const struct xfs_replay *, unsigned char *,
    uint64_t, uint32_t);
int xfs_valid_extent(const struct xfs_replay *, uint64_t, uint32_t);
void xfs_replay_unlinked(const struct xfs_replay *, unsigned char *, int);
void xfs_replay_final_counts(const struct xfs_replay *, unsigned char *);

#define XFS_FORK_DEV     0
#define XFS_FORK_LOCAL   1
#define XFS_FORK_EXTENTS 2
#define XFS_FORK_BTREE   3

enum xfs_fork_block {
        XFS_FORK_DATA,
        XFS_FORK_UNWRITTEN,
        XFS_FORK_METADATA
};

typedef void (*xfs_fork_visit)(void *, uint64_t, uint32_t, uint64_t,
    enum xfs_fork_block);

void xfs_walk_inode_forks(const struct xfs_replay *, const unsigned char *,
    const unsigned char *, xfs_fork_visit, void *);

void xfs_check_claim(unsigned char *, uint32_t, uint32_t, uint32_t, uint32_t);
uint64_t xfs_check_free_group(const struct xfs_replay *, unsigned char *, uint32_t,
    unsigned char *);
void xfs_check_native(const struct xfs_replay *, unsigned char *);
void xfs_replay_save(const char *, const unsigned char *, size_t);

#endif
