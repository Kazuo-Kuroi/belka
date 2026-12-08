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
#define XFS_SB_MAGIC    0x58465342u /* XFSB */
#define XFS_SB_BELKA    0x424c4b58u /* BLKX */
#define XFS_DINODE_CORE 96
#define XFS_INODE_CORE  100
/* Old superblock feature words, limited to features this reader understands. */
#define XFS_V4_ATTR     0x0010
#define XFS_V4_NLINK    0x0020
#define XFS_V4_ALIGN    0x0080
#define XFS_V4_DALIGN   0x0100
#define XFS_V4_LOGV2    0x0400
#define XFS_V4_SECTOR   0x0800
#define XFS_V4_EXTFLAGS 0x1000
#define XFS_V4_DIRV2    0x2000
#define XFS_V4_MOREBITS 0x8000
#define XFS_V4_MASK     (XFS_V4_ATTR | XFS_V4_NLINK | XFS_V4_ALIGN | \
        XFS_V4_DALIGN | XFS_V4_LOGV2 | XFS_V4_SECTOR | XFS_V4_EXTFLAGS | \
        XFS_V4_DIRV2 | XFS_V4_MOREBITS)
#define XFS_V4_F2_MASK  0x028au
#define XFS_V4_LAZYSB   0x0002u
#define XFS_V4_FTYPE    0x0200

#define XFS_AGI_MAGIC   0x58414749u
#define XFS_AGI_UNLINK  40
#define XFS_AGI_BUCKETS 64
#define XFS_IBT_MAGIC   0x49414254u
#define XFS_LOG_BASIC   512
#define XFS_LOG_MAGIC   0xfeedbabeu
#define XFS_LOG_MAXDATA  (256 * 1024)
#define XFS_LOG_MAXHDR   (XFS_LOG_MAXDATA / (32 * 1024) * XFS_LOG_BASIC)
#define XFS_LOG_OP_SIZE  12u
#define XFS_LOG_CHECKPOINT_OVERHEAD (3 * XFS_LOG_OP_SIZE + 16u)

#define XFS_LOG_LINUX_LE 1
#define XFS_LOG_LINUX_BE 2
#define XFS_LOG_IRIX_BE  3
#define XFS_LOG_BELKA_LE 0x424c5431u /* BLT1, revision 1 */
#define XFS_LOG_TRANS    0x69
#define XFS_LOG_CLIENT   0xaa
#define XFS_LOG_START    0x01
#define XFS_LOG_COMMIT   0x02
#define XFS_LOG_CONTINUE 0x04
#define XFS_LOG_RESUME   0x08
#define XFS_LOG_END      0x10
#define XFS_LOG_UNMOUNT  0x20

#define XFS_TRANS_MAGIC 0x5452414eu
#define XFS_CHECKPOINT  40
#define XFS_LI_EFI       0x1236u
#define XFS_LI_EFD       0x1237u
#define XFS_LI_INODE     0x123bu
#define XFS_LI_BUF       0x123cu

#define XFS_ILOG_CORE           0x001u
#define XFS_ILOG_DDATA          0x002u
#define XFS_ILOG_DEXT           0x004u
#define XFS_ILOG_DBROOT         0x008u
#define XFS_ILOG_DEV            0x010u
#define XFS_ILOG_ADATA          0x040u
#define XFS_ILOG_AEXT           0x080u
#define XFS_ILOG_ABROOT         0x100u
#define XFS_ILOG_DATA           (XFS_ILOG_DDATA | XFS_ILOG_DEXT | XFS_ILOG_DBROOT)
#define XFS_ILOG_ATTR           (XFS_ILOG_ADATA | XFS_ILOG_AEXT | XFS_ILOG_ABROOT)
#define XFS_INODE_MAGIC         0x494eu
#define XFS_DIFLAG_REALTIME     0x0001u /* di_flags: data on the realtime device */

#define XFS_BLF_INODE_BUF       0x0001u
#define XFS_BLF_CANCEL          0x0002u
#define XFS_BLFT_SHIFT          11
#define XFS_BLFT_BTREE          4
#define XFS_BLFT_AGF            5
#define XFS_BLFT_AGFL           6
#define XFS_BLFT_AGI            7
#define XFS_BLFT_DINO           8
#define XFS_BLFT_DIR_BLOCK      10
#define XFS_BLFT_DIR_DATA       11
#define XFS_BLFT_DIR_FREE       12
#define XFS_BLFT_DIR_LEAF1      13
#define XFS_BLFT_DIR_LEAFN      14
#define XFS_BLFT_DA_NODE        15
#define XFS_BLFT_SB             18
#define XFS_BUF_CHUNK           128
#define XFS_BUF_MAX_BYTES       (64 * 1024)
#define XFS_BUF_FORMAT_BYTES(bytes) (20 + 4 * (((bytes) / XFS_BUF_CHUNK + 31) / 32))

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

/* Nanoseconds since the earliest stock V4 timestamp. */
#define XFS_NATIVE_EPOCH INT64_C(-2147483648)
#define XFS_NSEC_PER_SEC UINT64_C(1000000000)

static inline int
xfs_native_time_pack(int64_t sec, int64_t nsec, uint64_t *raw)
{
        uint64_t seconds;

        if (sec < XFS_NATIVE_EPOCH || nsec < 0 || (uint64_t)nsec >= XFS_NSEC_PER_SEC)
                return -1;
        /* Use unsigned subtraction after checking the epoch to avoid signed overflow. */
        seconds = (uint64_t)sec - (uint64_t)XFS_NATIVE_EPOCH;
        if (seconds > (UINT64_MAX - (uint64_t)nsec) / XFS_NSEC_PER_SEC)
                return -1;
        *raw = seconds * XFS_NSEC_PER_SEC + (uint64_t)nsec;
        return 0;
}

static inline void
xfs_native_time_unpack(uint64_t raw, int64_t *sec, uint32_t *nsec)
{
        *sec = (int64_t)(raw / XFS_NSEC_PER_SEC) + XFS_NATIVE_EPOCH;
        *nsec = (uint32_t)(raw % XFS_NSEC_PER_SEC);
}

enum xfs_inobt_result {
        XFS_INOBT_INVALID,
        XFS_INOBT_ALLOCATED,
        XFS_INOBT_FREE,
        XFS_INOBT_CHILD
};

/* Return the next child block or the matching record offset in a leaf. */
static inline enum xfs_inobt_result
xfs_inobt_lookup(const unsigned char *p, unsigned level, unsigned inop_shift,
    uint32_t agblocks, uint32_t agino, uint32_t *position)
{
        unsigned stride = level == 0 ? 16 : 4;
        unsigned max = (XFS_BLOCK_SIZE - 16) / (level == 0 ? 16 : 8);
        unsigned count = xfs_be16(p + 6), choice = 0;
        uint32_t previous = 0;

        if (xfs_be32(p) != XFS_IBT_MAGIC || xfs_be16(p + 4) != level ||
            count == 0 || count > max)
                return XFS_INOBT_INVALID;
        for (unsigned i = 0; i < count; i++) {
                uint32_t key = xfs_be32(p + 16 + i * stride);

                if ((i != 0 && key <= previous) || (key >> inop_shift) >= agblocks)
                        return XFS_INOBT_INVALID;
                previous = key;
                if (key <= agino)
                        choice = i + 1;
        }
        if (choice == 0)
                return XFS_INOBT_INVALID;
        if (level == 0) {
                const unsigned char *record = p + 16 + (choice - 1) * stride;
                uint32_t slot = agino - xfs_be32(record);

                if (slot >= 64)
                        return XFS_INOBT_INVALID;
                *position = (uint32_t)(record - p);
                return xfs_be64(record + 8) & (UINT64_C(1) << slot) ?
                    XFS_INOBT_FREE : XFS_INOBT_ALLOCATED;
        }
        *position = xfs_be32(p + 16 + (max + choice - 1) * 4);
        return XFS_INOBT_CHILD;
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

struct xfs_log_extent_item {
        uint64_t id;
        uint32_t count;
        unsigned stride;
        const unsigned char *extents;
};

int xfs_log_extent_decode(const unsigned char *, size_t,
    struct xfs_log_extent_item *);
void xfs_log_inode_core(unsigned char *, const unsigned char *, int);
void xfs_log_swap_core(unsigned char *, const unsigned char *, int);
uint32_t xfs_log_stamp(const unsigned char *);
int xfs_log_decode(const unsigned char *, const unsigned char *,
    unsigned, uint32_t, uint32_t, struct xfs_log_record *);
int xfs_log_unpack(const struct xfs_log_record *, const unsigned char *,
    unsigned char *, uint32_t);
int xfs_log_next(const unsigned char *, size_t, size_t *, struct xfs_log_op *);
struct xfs_log_emit {
        const unsigned char *uuid;
        uint64_t lsn, tail, previous;
        uint32_t ring_blocks, size, format; /* zero selects the stock encoder */
        unsigned alignment;
};

struct xfs_log_vector {
        const unsigned char *bytes;
        size_t length;
};

#define XFS_LOG_RESERVE_NOSPC (-2)

struct xfs_log_recovery_records {
        unsigned checkpoint_blocks, clean_blocks;
        uint64_t clean_lsn;
};

/* Encode complete Linux little-endian checkpoints and reserve their clean tail. */
int xfs_log_encode_full_buffer(unsigned char *, size_t, uint64_t, unsigned,
    unsigned);
int xfs_log_encode_cancel_buffer(unsigned char *, size_t, uint64_t, unsigned);
int xfs_log_encode_buffer_chunks(unsigned char *, size_t, uint64_t, unsigned,
    unsigned, uint32_t);
int xfs_log_encode_inode_link(unsigned char *, size_t, uint64_t, unsigned, unsigned);
#define XFS_LOG_INODE_FORMAT 56
int xfs_log_encode_inode(unsigned char *, size_t, uint64_t, uint64_t, unsigned,
    unsigned);
int xfs_log_encode_inode_extents(unsigned char *, size_t, uint64_t, uint64_t,
    unsigned, unsigned, unsigned);
int xfs_log_encode_inode_fork(unsigned char *, size_t, uint64_t, uint64_t,
    unsigned, unsigned, unsigned, unsigned);
struct xfs_log_free_extent {
        uint64_t fsb;
        uint32_t blocks;
};
int xfs_log_encode_efi(unsigned char *, size_t, uint64_t,
    const struct xfs_log_free_extent *, uint32_t);
int xfs_log_encode_efd(unsigned char *, size_t, const struct xfs_log_extent_item *);
int xfs_log_encode_checkpoint(unsigned char *, size_t, const struct xfs_log_emit *,
    uint32_t, const struct xfs_log_vector *, size_t);
int xfs_log_encode_recovery(unsigned char *, size_t, unsigned char *, size_t,
    const struct xfs_log_emit *, uint32_t, const struct xfs_log_vector *, size_t,
    struct xfs_log_recovery_records *);
int xfs_log_encode_clean(unsigned char *, size_t, const unsigned char *,
    unsigned, uint32_t, uint32_t, uint64_t, uint64_t);
int xfs_log_encode_clean_format(unsigned char *, size_t, const unsigned char *,
    unsigned, uint32_t, uint32_t, uint64_t, uint64_t, uint32_t);
int xfs_log_encode_native_clean(unsigned char *, size_t, const unsigned char *,
    unsigned, uint32_t, uint32_t);
int xfs_log_unmount(const unsigned char *, size_t, uint32_t);

#endif
