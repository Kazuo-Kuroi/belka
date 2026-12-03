/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */
#ifndef _FS_XFS_XFS_H_
#define _FS_XFS_XFS_H_

#include <sys/synch.h>
#include <sys/vnode.h>

#define XFS_BLOCK_SIZE  4096
#define XFS_INODE_CORE  100
#define XFS_DIR_SPACE   (UINT64_C(1) << 35)
#define XFS_HASH_SIZE   64

struct blkdev;

struct xfs_args {
        struct blkdev *dev;
        int rdonly;
};

struct xfs_mount {
        struct blkdev *dev;
        struct vfs *vfs;
        struct mutex lock;
        struct xfs_inode *inodes[XFS_HASH_SIZE];
        uint64_t blocks, root, log_start, icount, ifree, fdblocks;
        uint32_t agblocks, agcount, log_blocks, sector_size, inode_size;
        uint8_t ag_shift, inop_shift, dir_shift, ftype;
        uint8_t uuid[16];
};

enum xfs_fork_format {
        XFS_LOCAL = 1,
        XFS_EXTENTS = 2,
        XFS_BTREE = 3
};

struct xfs_inode {
        struct xfs_mount *mount;
        struct xfs_inode *next;
        struct vnode *vp;
        struct vattr attr;
        uint32_t nextents;
        uint16_t fork_size;
        uint8_t format;
        unsigned char fork[];
};

struct xfs_extent {
        uint64_t start, disk;
        uint32_t count;
        int unwritten;
};

static inline uint16_t
xfs_be16(const unsigned char *p)
{
        return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

static inline uint32_t
xfs_be32(const unsigned char *p)
{
        return (uint32_t)xfs_be16(p) << 16 | xfs_be16(p + 2);
}

static inline uint64_t
xfs_be64(const unsigned char *p)
{
        return (uint64_t)xfs_be32(p) << 32 | xfs_be32(p + 4);
}

int xfs_super(struct xfs_mount *);
int xfs_clean_log(struct xfs_mount *);
int xfs_read_inode(struct xfs_mount *, uint64_t, struct xfs_inode **);
void xfs_free_inode(struct xfs_inode *);
int xfs_find_extent(struct xfs_inode *, uint64_t, struct xfs_extent *);
int xfs_read_block(struct xfs_mount *, uint64_t, void *);
int xfs_vget(struct xfs_mount *, uint64_t, struct vnode **);
int xfs_lookup(struct vnode *, const char *, struct vnode **, struct cred *);
int xfs_readdir(struct vnode *, struct uio *, int *, struct cred *);

#endif
