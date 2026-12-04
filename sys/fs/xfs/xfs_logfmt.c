/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* Byte-level V2 journal decoding shared by the kernel and host tests. */
#include "fs/xfs/xfs_format.h"

#define LOG_CYCLE_SLOTS 64
#define LOG_CYCLE_BYTES (LOG_CYCLE_SLOTS * XFS_LOG_BASIC)
#define LOG_OP_SIZE     12

uint32_t
xfs_log_stamp(const unsigned char *p)
{
        unsigned first = xfs_be32(p);

        return first == XFS_LOG_MAGIC ? xfs_be32(p + 4) : first;
}

int
xfs_log_decode(const unsigned char *h, const unsigned char *uuid,
    unsigned alignment, uint32_t ring_blocks, uint32_t block,
    struct xfs_log_record *rec)
{
        uint32_t cycle = xfs_be32(h + 4), size = xfs_be32(h + 320);
        uint32_t length = xfs_be32(h + 12), ops = xfs_be32(h + 40);
        uint32_t format = xfs_be32(h + 300), headers, bytes;
        uint64_t tail = xfs_be64(h + 24), lsn = xfs_be64(h + 16);
        uint32_t tail_cycle = (uint32_t)(tail >> 32);

        if ((alignment != 512 && alignment != 4096) || block >= ring_blocks ||
            xfs_be32(h) != XFS_LOG_MAGIC || xfs_be32(h + 8) != 2 ||
            cycle == 0 || cycle >= XFS_LOG_MAGIC ||
            (lsn >> 32) != cycle || (uint32_t)lsn != block ||
            tail_cycle == 0 || tail_cycle > cycle || cycle - tail_cycle > 1 ||
            (uint32_t)tail >= ring_blocks || tail > lsn ||
            (format != XFS_LOG_LINUX_LE && format != XFS_LOG_LINUX_BE &&
            format != XFS_LOG_IRIX_BE) || size < 16384 ||
            size > XFS_LOG_MAXDATA || (size & (size - 1)) != 0 ||
            block % (alignment / XFS_LOG_BASIC) != 0 ||
            length < LOG_OP_SIZE || length > size || (length & 3) != 0 ||
            ops == 0 ||
            ops > length / LOG_OP_SIZE)
                return -1;
        for (unsigned i = 0; i < 16; i++)
                if (h[304 + i] != uuid[i])
                        return -1;

        headers = (size + LOG_CYCLE_BYTES - 1) / LOG_CYCLE_BYTES * XFS_LOG_BASIC;
        bytes = (headers + length + alignment - 1) & ~(alignment - 1);
        if (bytes / XFS_LOG_BASIC > ring_blocks)
                return -1;
        rec->lsn = lsn;
        rec->tail = tail;
        rec->previous = xfs_be32(h + 36);
        rec->operations = ops;
        rec->format = format;
        rec->checksum = xfs_le32(h + 32);
        rec->data_bytes = length;
        rec->header_bytes = headers;
        rec->disk_blocks = bytes / XFS_LOG_BASIC;
        return 0;
}

static uint32_t
crc32c_bytes(uint32_t crc, const unsigned char *p, size_t length)
{
        while (length-- != 0) {
                crc ^= *p++;
                for (unsigned i = 0; i < 8; i++)
                        crc = (crc >> 1) ^ ((0u - (crc & 1)) & 0x82f63b78u);
        }
        return crc;
}

static uint32_t
log_checksum(const struct xfs_log_record *rec, const unsigned char *h,
    const unsigned char *data, unsigned main_size)
{
        static const unsigned char zero[4];
        uint32_t crc = crc32c_bytes(UINT32_MAX, h, 32);

        crc = crc32c_bytes(crc, zero, sizeof(zero));
        crc = crc32c_bytes(crc, h + 36, main_size - 36);
        for (unsigned i = XFS_LOG_BASIC; i < rec->header_bytes; i += XFS_LOG_BASIC)
                crc = crc32c_bytes(crc, h + i, 4 + LOG_CYCLE_SLOTS * 4);
        return ~crc32c_bytes(crc, data, rec->data_bytes);
}

/* The caller provides sectors in journal order, with wrap already handled. */
int
xfs_log_unpack(const struct xfs_log_record *rec, const unsigned char *headers,
    unsigned char *data, uint32_t ring_blocks)
{
        uint32_t cycle = (uint32_t)(rec->lsn >> 32), block = (uint32_t)rec->lsn;
        unsigned sectors = rec->header_bytes / XFS_LOG_BASIC;

        if (rec->checksum != 0 &&
            rec->checksum != log_checksum(rec, headers, data, 328) &&
            rec->checksum != log_checksum(rec, headers, data, 324))
                return -1;

        for (unsigned i = 1; i < sectors; i++) {
                uint32_t expected = cycle + ((uint64_t)block + i >= ring_blocks);

                if (xfs_be32(headers + i * XFS_LOG_BASIC) != expected)
                        return -1;
        }
        for (unsigned i = 0; i * XFS_LOG_BASIC < rec->data_bytes; i++) {
                const unsigned char *h = headers + i / LOG_CYCLE_SLOTS * XFS_LOG_BASIC;
                unsigned offset = (i < LOG_CYCLE_SLOTS ? 44 : 4) +
                    i % LOG_CYCLE_SLOTS * 4;
                unsigned char *p = data + i * XFS_LOG_BASIC;
                uint32_t expected = cycle +
                    ((uint64_t)block + sectors + i >= ring_blocks);

                if (rec->data_bytes - i * XFS_LOG_BASIC < 4 ||
                    xfs_be32(p) != expected)
                        return -1;
                for (unsigned j = 0; j < 4; j++)
                        p[j] = h[offset + j];
        }
        return 0;
}

int
xfs_log_next(const unsigned char *data, size_t length, size_t *cursor,
    struct xfs_log_op *op)
{
        const unsigned char *p;
        size_t available;
        uint32_t bytes;

        if (*cursor > length || (available = length - *cursor) < LOG_OP_SIZE)
                return -1;
        p = data + *cursor;
        bytes = xfs_be32(p + 4);
        if (bytes > available - LOG_OP_SIZE || (bytes & 3) != 0 ||
            xfs_be16(p + 10) != 0)
                return -1;
        op->tid = xfs_be32(p);
        op->length = bytes;
        op->client = p[8];
        op->flags = p[9];
        op->data = p + LOG_OP_SIZE;
        *cursor += LOG_OP_SIZE + bytes;
        return 0;
}

int
xfs_log_unmount(const unsigned char *p, size_t length, uint32_t format)
{
        /* Linux records a zero length for this item. mkfs includes it. */
        return length >= LOG_OP_SIZE + 8 &&
            (xfs_be32(p + 4) == 0 || xfs_be32(p + 4) == 8) &&
            p[8] == XFS_LOG_CLIENT && p[9] == XFS_LOG_UNMOUNT &&
            xfs_be16(p + LOG_OP_SIZE) ==
                (format == XFS_LOG_LINUX_LE ? 0x6e55 : 0x556e);
}

static void
log_store32(unsigned char *p, uint32_t value)
{
        for (unsigned i = 0; i < 4; i++)
                p[i] = (unsigned char)(value >> (24 - 8 * i));
}

/* Encode a single V2 clean-unmount record into contiguous host storage. */
int
xfs_log_encode_clean(unsigned char *p, size_t capacity, const unsigned char *uuid,
    unsigned alignment, uint32_t ring_blocks, uint32_t size, uint64_t lsn,
    uint64_t previous)
{
        uint32_t cycle = (uint32_t)(lsn >> 32), block = (uint32_t)lsn;
        unsigned headers, bytes, length;
        unsigned char *data;
        struct xfs_log_record rec;

        if ((alignment != 512 && alignment != 4096) || size < 16384 ||
            size > XFS_LOG_MAXDATA || (size & (size - 1)) != 0 ||
            cycle == 0 || cycle >= XFS_LOG_MAGIC || block >= ring_blocks ||
            block % (alignment / XFS_LOG_BASIC) != 0)
                return -1;
        headers = (size + LOG_CYCLE_BYTES - 1) / LOG_CYCLE_BYTES * XFS_LOG_BASIC;
        bytes = (headers + LOG_OP_SIZE + 8 + alignment - 1) & ~(alignment - 1);
        length = bytes - headers;
        if (bytes > capacity || bytes / XFS_LOG_BASIC > ring_blocks ||
            (cycle == XFS_LOG_MAGIC - 1 &&
                (uint64_t)block + bytes / XFS_LOG_BASIC > ring_blocks))
                return -1;
        for (unsigned i = 0; i < bytes; i++)
                p[i] = 0;
        log_store32(p, XFS_LOG_MAGIC);
        log_store32(p + 4, cycle);
        log_store32(p + 8, 2);
        log_store32(p + 12, length);
        log_store32(p + 16, cycle);
        log_store32(p + 20, block);
        log_store32(p + 24, (uint32_t)(previous >> 32));
        log_store32(p + 28, (uint32_t)previous);
        log_store32(p + 36, (uint32_t)previous);
        log_store32(p + 40, 1);
        log_store32(p + 300, XFS_LOG_LINUX_LE);
        for (unsigned i = 0; i < 16; i++)
                p[304 + i] = uuid[i];
        log_store32(p + 320, size);

        data = p + headers;
        data[8] = XFS_LOG_CLIENT;
        data[9] = XFS_LOG_UNMOUNT;
        data[12] = 0x6e;
        data[13] = 0x55;
        for (unsigned i = 1; i < bytes / XFS_LOG_BASIC; i++)
                log_store32(p + i * XFS_LOG_BASIC,
                    cycle + ((uint64_t)block + i >= ring_blocks));

        if (xfs_log_decode(p, uuid, alignment, ring_blocks, block, &rec) != 0)
                return -1;
        uint32_t crc = log_checksum(&rec, p, data, 328);

        for (unsigned i = 0; i < 4; i++)
                p[32 + i] = (unsigned char)(crc >> (8 * i));
        return (int)rec.disk_blocks;
}

void
xfs_log_inode_core(unsigned char *disk, const unsigned char *log)
{
        /* Field widths in byte order, including the V2 padding at 24. */
        static const unsigned char widths[] = {
                2, 2, 1, 1, 2, 4, 4, 4, 2, 2,
                1, 1, 1, 1, 1, 1, 2,
                4, 4, 4, 4, 4, 4, 8, 8, 4, 4, 2, 1, 1, 4, 2, 2, 4
        };

        for (unsigned i = 0, off = 0; i < sizeof(widths); i++) {
                unsigned width = widths[i];

                for (unsigned j = 0; j < width; j++)
                        disk[off + j] = log[off + width - 1 - j];
                off += width;
        }
        /* Recovery starts the home flush counter over. */
        disk[30] = disk[31] = 0;
}

int
xfs_log_extent_decode(const unsigned char *p, size_t length,
    struct xfs_log_extent_item *item)
{
        const unsigned header = 16;
        size_t bytes, stride;
        uint32_t count;

        if (length < header || xfs_le16(p + 2) != 1)
                return -1;
        count = xfs_le32(p + 4);
        bytes = length - header;
        if (count == 0 || bytes % count != 0)
                return -1;
        stride = bytes / count;
        if (stride != 12 && stride != 16)
                return -1;
        item->id = xfs_le64(p + 8);
        item->count = count;
        item->stride = (unsigned)stride;
        item->extents = p + header;
        return 0;
}
