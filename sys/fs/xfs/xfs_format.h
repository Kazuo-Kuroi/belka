/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */
#ifndef _FS_XFS_FORMAT_H_
#define _FS_XFS_FORMAT_H_

#include <stddef.h>
#include <stdint.h>

#define XFS_BLOCK_SIZE  4096
#define XFS_DINODE_CORE 96
#define XFS_INODE_CORE  100
#define XFS_LOG_BASIC   512
#define XFS_LOG_MAGIC   0xfeedbabeu
#define XFS_LOG_MAXDATA  (256 * 1024)
#define XFS_LOG_MAXHDR   (XFS_LOG_MAXDATA / (32 * 1024) * XFS_LOG_BASIC)

#define XFS_LOG_LINUX_LE 1
#define XFS_LOG_LINUX_BE 2
#define XFS_LOG_IRIX_BE  3
#define XFS_LOG_TRANS    0x69
#define XFS_LOG_CLIENT   0xaa
#define XFS_LOG_START    0x01
#define XFS_LOG_COMMIT   0x02
#define XFS_LOG_CONTINUE 0x04
#define XFS_LOG_RESUME   0x08
#define XFS_LOG_END      0x10
#define XFS_LOG_UNMOUNT  0x20

#define XFS_LI_INODE     0x123bu
#define XFS_LI_BUF       0x123cu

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

static inline uint16_t
xfs_le16(const unsigned char *p)
{
        return (uint16_t)((uint16_t)p[1] << 8 | p[0]);
}

static inline uint32_t
xfs_le32(const unsigned char *p)
{
        return (uint32_t)xfs_le16(p + 2) << 16 | xfs_le16(p);
}

static inline uint64_t
xfs_le64(const unsigned char *p)
{
        return (uint64_t)xfs_le32(p + 4) << 32 | xfs_le32(p);
}

struct xfs_log_record {
        uint64_t lsn, tail;
        uint32_t previous, operations, format, checksum;
        uint32_t data_bytes, header_bytes, disk_blocks;
};

struct xfs_log_op {
        uint32_t tid, length;
        uint8_t client, flags;
        const unsigned char *data;
};

uint32_t xfs_log_stamp(const unsigned char *);
int xfs_log_decode(const unsigned char *, const unsigned char *,
    unsigned, uint32_t, uint32_t, struct xfs_log_record *);
int xfs_log_unpack(const struct xfs_log_record *, const unsigned char *,
    unsigned char *, uint32_t);
int xfs_log_next(const unsigned char *, size_t, size_t *, struct xfs_log_op *);
int xfs_log_unmount(const unsigned char *, size_t, uint32_t);

#endif
