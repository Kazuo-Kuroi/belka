/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* Byte-level V2 journal codec shared by the kernel and host tools. */
#include "fs/xfs/xfs_format.h"

#define LOG_CYCLE_SLOTS 64
#define LOG_CYCLE_BYTES (LOG_CYCLE_SLOTS * XFS_LOG_BASIC)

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
            format != XFS_LOG_IRIX_BE && format != XFS_LOG_BELKA_LE) || size < 16384 ||
            size > XFS_LOG_MAXDATA || (size & (size - 1)) != 0 ||
            block % (alignment / XFS_LOG_BASIC) != 0 ||
            length < XFS_LOG_OP_SIZE || length > size || (length & 3) != 0 ||
            ops == 0 ||
            ops > length / XFS_LOG_OP_SIZE)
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

        if (rec->format == XFS_LOG_BELKA_LE) {
                if (rec->checksum != log_checksum(rec, headers, data, 328))
                        return -1;
        } else if (rec->checksum != 0 &&
            rec->checksum != log_checksum(rec, headers, data, 328) &&
            rec->checksum != log_checksum(rec, headers, data, 324)) {
                return -1;
        }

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

        if (*cursor > length || (available = length - *cursor) < XFS_LOG_OP_SIZE)
                return -1;
        p = data + *cursor;
        bytes = xfs_be32(p + 4);
        if (bytes > available - XFS_LOG_OP_SIZE || (bytes & 3) != 0 ||
            xfs_be16(p + 10) != 0)
                return -1;
        op->tid = xfs_be32(p);
        op->length = bytes;
        op->client = p[8];
        op->flags = p[9];
        op->data = p + XFS_LOG_OP_SIZE;
        *cursor += XFS_LOG_OP_SIZE + bytes;
        return 0;
}

int
xfs_log_unmount(const unsigned char *p, size_t length, uint32_t format)
{
        if (format == XFS_LOG_BELKA_LE)
                return length >= XFS_LOG_OP_SIZE + 8 && xfs_be32(p + 4) == 8 &&
                    p[8] == XFS_LOG_CLIENT && p[9] == XFS_LOG_UNMOUNT &&
                    xfs_be16(p + XFS_LOG_OP_SIZE) == 0x6e55;
        /* Linux records a zero length for this item. mkfs includes it. */
        return length >= XFS_LOG_OP_SIZE + 8 &&
            (xfs_be32(p + 4) == 0 || xfs_be32(p + 4) == 8) &&
            p[8] == XFS_LOG_CLIENT && p[9] == XFS_LOG_UNMOUNT &&
            xfs_be16(p + XFS_LOG_OP_SIZE) ==
                (format == XFS_LOG_LINUX_LE ? 0x6e55 : 0x556e);
}

static void
log_store32(unsigned char *p, uint32_t value)
{
        for (unsigned i = 0; i < 4; i++)
                p[i] = (unsigned char)(value >> (24 - 8 * i));
}

static void
log_store_le32(unsigned char *p, uint32_t value)
{
        for (unsigned i = 0; i < 4; i++)
                p[i] = (unsigned char)(value >> (8 * i));
}

static unsigned char *
init_record(unsigned char *p, size_t capacity, const struct xfs_log_emit *emit,
    unsigned payload, unsigned ops, uint32_t format, struct xfs_log_record *rec)
{
        uint32_t cycle = (uint32_t)(emit->lsn >> 32), block = (uint32_t)emit->lsn;
        unsigned alignment = emit->alignment, size = emit->size;
        unsigned headers, bytes, length;

        if ((format != XFS_LOG_LINUX_LE && format != XFS_LOG_BELKA_LE) ||
            (alignment != 512 && alignment != 4096) || size < 16384 ||
            size > XFS_LOG_MAXDATA || (size & (size - 1)) != 0 ||
            payload > size || cycle == 0 || cycle >= XFS_LOG_MAGIC ||
            block >= emit->ring_blocks || block % (alignment / XFS_LOG_BASIC) != 0)
                return NULL;
        headers = (size + LOG_CYCLE_BYTES - 1) / LOG_CYCLE_BYTES * XFS_LOG_BASIC;
        bytes = (headers + payload + alignment - 1) & ~(alignment - 1);
        length = bytes - headers;
        if (bytes > capacity || bytes / XFS_LOG_BASIC > emit->ring_blocks ||
            (cycle == XFS_LOG_MAGIC - 1 &&
                (uint64_t)block + bytes / XFS_LOG_BASIC > emit->ring_blocks))
                return NULL;
        for (unsigned i = 0; i < bytes; i++)
                p[i] = 0;
        log_store32(p, XFS_LOG_MAGIC);
        log_store32(p + 4, cycle);
        log_store32(p + 8, 2);
        log_store32(p + 12, length);
        log_store32(p + 16, cycle);
        log_store32(p + 20, block);
        log_store32(p + 24, (uint32_t)(emit->tail >> 32));
        log_store32(p + 28, (uint32_t)emit->tail);
        log_store32(p + 36, (uint32_t)emit->previous);
        log_store32(p + 40, ops);
        log_store32(p + 300, format);
        for (unsigned i = 0; i < 16; i++)
                p[304 + i] = emit->uuid[i];
        log_store32(p + 320, size);
        if (xfs_log_decode(p, emit->uuid, alignment, emit->ring_blocks, block, rec) != 0)
                return NULL;
        return p + headers;
}

static int
pack_record(unsigned char *p, unsigned char *data, const struct xfs_log_record *rec,
    uint32_t ring)
{
        uint32_t cycle = (uint32_t)(rec->lsn >> 32), block = (uint32_t)rec->lsn;
        unsigned headers = rec->header_bytes / XFS_LOG_BASIC;

        for (unsigned i = 1; i < headers; i++)
                log_store32(p + i * XFS_LOG_BASIC, cycle + ((uint64_t)block + i >= ring));
        for (unsigned i = 0; i < rec->disk_blocks - headers; i++) {
                unsigned char *h = p + i / LOG_CYCLE_SLOTS * XFS_LOG_BASIC;
                unsigned offset = (i < LOG_CYCLE_SLOTS ? 44 : 4) + i % LOG_CYCLE_SLOTS * 4;
                unsigned char *chunk = data + i * XFS_LOG_BASIC;

                log_store32(h + offset, xfs_be32(chunk));
                log_store32(chunk, cycle + ((uint64_t)block + headers + i >= ring));
        }
        log_store_le32(p + 32, log_checksum(rec, p, data, 328));
        return (int)rec->disk_blocks;
}

int
xfs_log_encode_clean_format(unsigned char *p, size_t capacity, const unsigned char *uuid,
    unsigned alignment, uint32_t ring_blocks, uint32_t size, uint64_t lsn,
    uint64_t previous, uint32_t format)
{
        struct xfs_log_emit emit = {
                .uuid = uuid, .lsn = lsn, .tail = previous, .previous = previous,
                .ring_blocks = ring_blocks, .size = size, .alignment = alignment
        };
        struct xfs_log_record rec;
        unsigned char *data = init_record(p, capacity, &emit, XFS_LOG_OP_SIZE + 8, 1, format, &rec);

        if (data == NULL)
                return -1;
        if (format == XFS_LOG_BELKA_LE)
                log_store32(data + 4, 8);
        data[8] = XFS_LOG_CLIENT;
        data[9] = XFS_LOG_UNMOUNT;
        data[12] = 0x6e;
        data[13] = 0x55;
        return pack_record(p, data, &rec, ring_blocks);
}

int
xfs_log_encode_clean(unsigned char *p, size_t capacity, const unsigned char *uuid,
    unsigned alignment, uint32_t ring_blocks, uint32_t size, uint64_t lsn,
    uint64_t previous)
{
        return xfs_log_encode_clean_format(p, capacity, uuid, alignment, ring_blocks, size, lsn,
            previous, XFS_LOG_LINUX_LE);
}

int
xfs_log_encode_native_clean(unsigned char *p, size_t capacity, const unsigned char *uuid,
    unsigned alignment, uint32_t ring_blocks, uint32_t size)
{
        const uint64_t first = UINT64_C(1) << 32;

        return xfs_log_encode_clean_format(p, capacity, uuid, alignment, ring_blocks, size, first, first,
            XFS_LOG_BELKA_LE);
}

static unsigned char *
checkpoint_op(unsigned char *p, uint32_t tid, unsigned flags, unsigned length)
{
        log_store32(p, tid);
        log_store32(p + 4, length);
        p[8] = XFS_LOG_TRANS;
        p[9] = (unsigned char)flags;
        return p + XFS_LOG_OP_SIZE;
}

int
xfs_log_encode_checkpoint(unsigned char *p, size_t capacity, const struct xfs_log_emit *emit,
    uint32_t tid, const struct xfs_log_vector *vectors, size_t count)
{
        struct xfs_log_record rec;
        uint32_t format = emit->format != 0 ? emit->format : XFS_LOG_LINUX_LE;
        unsigned payload = XFS_LOG_CHECKPOINT_OVERHEAD, remaining = 0;
        unsigned char *data, *op;

        if (vectors == NULL || count == 0 || count > XFS_LOG_MAXDATA / XFS_LOG_OP_SIZE)
                return -1;
        if (emit->previous != UINT64_MAX &&
            ((uint32_t)emit->previous >= emit->ring_blocks ||
                (emit->previous >> 32) == 0 || emit->previous >= emit->lsn ||
                (emit->lsn >> 32) - (emit->previous >> 32) > 1))
                return -1;
        for (size_t i = 0; i < count; i++) {
                size_t length = vectors[i].length;

                if (vectors[i].bytes == NULL || length == 0 || length % 4 != 0 ||
                    payload > XFS_LOG_MAXDATA - XFS_LOG_OP_SIZE ||
                    length > XFS_LOG_MAXDATA - payload - XFS_LOG_OP_SIZE)
                        return -1;
                if (remaining == 0) {
                        if (length < 4)
                                return -1;
                        remaining = xfs_le16(vectors[i].bytes + 2);
                        if (remaining == 0 || remaining > count - i)
                                return -1;
                }
                remaining--;
                payload += XFS_LOG_OP_SIZE + (unsigned)length;
        }
        data = init_record(p, capacity, emit, payload, (unsigned)count + 3, format, &rec);
        if (data == NULL)
                return -1;
        op = checkpoint_op(data, tid, XFS_LOG_START, 0);
        op = checkpoint_op(op, tid, 0, 16);
        log_store_le32(op, XFS_TRANS_MAGIC);
        log_store_le32(op + 4, XFS_CHECKPOINT);
        log_store_le32(op + 12, (unsigned)count);
        op += 16;
        for (size_t i = 0; i < count; i++) {
                op = checkpoint_op(op, tid, 0, (unsigned)vectors[i].length);
                for (size_t j = 0; j < vectors[i].length; j++)
                        op[j] = vectors[i].bytes[j];
                op += vectors[i].length;
        }
        (void)checkpoint_op(op, tid, XFS_LOG_COMMIT, 0);
        return pack_record(p, data, &rec, emit->ring_blocks);
}

int
xfs_log_encode_recovery(unsigned char *checkpoint, size_t checkpoint_capacity,
    unsigned char *clean, size_t clean_capacity, const struct xfs_log_emit *emit,
    uint32_t tid, const struct xfs_log_vector *vectors, size_t count,
    struct xfs_log_recovery_records *records)
{
        uint32_t ring = emit->ring_blocks;
        int redo, marker;
        uint64_t tail, head, at, clean_lsn;

        redo = xfs_log_encode_checkpoint(checkpoint, checkpoint_capacity, emit,
            tid, vectors, count);
        if (redo < 0)
                return -1;
        head = (emit->lsn >> 32) * ring + (uint32_t)emit->lsn;
        tail = (emit->tail >> 32) * ring + (uint32_t)emit->tail;
        if (head - tail > ring || (uint64_t)redo > ring - (head - tail))
                return XFS_LOG_RESERVE_NOSPC;
        at = head + (unsigned)redo;
        clean_lsn = (at / ring << 32) | (at % ring);
        marker = xfs_log_encode_clean_format(clean, clean_capacity, emit->uuid, emit->alignment,
            ring, emit->size, clean_lsn, emit->lsn,
            emit->format != 0 ? emit->format : XFS_LOG_LINUX_LE);
        /* The checkpoint and clean marker must leave the original active log intact. */
        if (marker < 0)
                return -1;
        if ((uint64_t)marker > ring - (at - tail))
                return XFS_LOG_RESERVE_NOSPC;
        records->checkpoint_blocks = (unsigned)redo;
        records->clean_blocks = (unsigned)marker;
        records->clean_lsn = clean_lsn;
        return 0;
}

/*
 * Reverse each field of a V2 inode core between the big-endian home layout
 * and the little-endian log layout. The swap is its own inverse.
 */
void
xfs_log_swap_core(unsigned char *dst, const unsigned char *src, int native)
{
        /* Field widths in byte order, including the V2 padding at 24. */
        static const unsigned char widths[] = {
                2, 2, 1, 1, 2, 4, 4, 4, 2, 2,
                1, 1, 1, 1, 1, 1, 2,
                4, 4, 4, 4, 4, 4, 8, 8, 4, 4, 2, 1, 1, 4, 2, 2, 4
        };

        for (unsigned i = 0, off = 0; i < sizeof(widths); i++) {
                unsigned width = widths[i];

                /* A native time occupies one eight-byte field, at the same offset. */
                if (native && off >= 32 && off < 56)
                        width += widths[++i];
                for (unsigned j = 0; j < width; j++)
                        dst[off + j] = src[off + width - 1 - j];
                off += width;
        }
}

void
xfs_log_inode_core(unsigned char *disk, const unsigned char *log, int native)
{
        xfs_log_swap_core(disk, log, native);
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

static int
encode_buffer_format(unsigned char *p, size_t capacity, uint64_t block,
    unsigned sectors, unsigned flags, int cancelled)
{
        if (sectors == 0 || sectors > XFS_BUF_MAX_BYTES / XFS_LOG_BASIC)
                return -1;
        unsigned chunks = sectors * (XFS_LOG_BASIC / XFS_BUF_CHUNK);
        unsigned words = (chunks + 31) / 32;
        unsigned bytes = XFS_BUF_FORMAT_BYTES(sectors * XFS_LOG_BASIC);

        if (bytes > capacity)
                return -1;
        log_store_le32(p, XFS_LI_BUF | ((cancelled ? 1u : 2u) << 16));
        log_store_le32(p + 4, (sectors << 16) | flags);
        log_store_le32(p + 8, (uint32_t)block);
        log_store_le32(p + 12, (uint32_t)(block >> 32));
        log_store_le32(p + 16, words);
        for (unsigned i = 0; i < words; i++) {
                unsigned bits = chunks - i * 32;

                uint32_t map = bits < 32 ? (UINT32_C(1) << bits) - 1 : UINT32_MAX;

                log_store_le32(p + 20 + i * 4, cancelled ? 0 : map);
        }
        return (int)bytes;
}

/* One format vector, followed by a vector with the full buffer contents. */
int
xfs_log_encode_full_buffer(unsigned char *p, size_t capacity, uint64_t block,
    unsigned sectors, unsigned type)
{
        if (type != 0 && (type < XFS_BLFT_BTREE || type > XFS_BLFT_SB))
                return -1;
        return encode_buffer_format(p, capacity, block, sectors, type << XFS_BLFT_SHIFT, 0);
}

int
xfs_log_encode_cancel_buffer(unsigned char *p, size_t capacity, uint64_t block,
    unsigned sectors)
{
        return encode_buffer_format(p, capacity, block, sectors, XFS_BLF_CANCEL, 1);
}

/*
 * The 56-byte Linux 64-bit inode item format: the inode number and the
 * buffer (basic blocks) and byte offset that hold it. The logged core
 * follows as a second vector. With extent_bytes nonzero, a third vector
 * holds that many bytes of data fork extent records, as on disk.
 */
int
xfs_log_encode_inode_extents(unsigned char *p, size_t capacity, uint64_t ino,
    uint64_t block, unsigned blocks, unsigned offset, unsigned extent_bytes)
{
        if (extent_bytes % 16 != 0)
                return -1;
        return xfs_log_encode_inode_fork(p, capacity, ino, block, blocks, offset,
            XFS_ILOG_DEXT, extent_bytes);
}

/*
 * An inode item with the core and, when bytes is not zero, a data fork
 * region of that many bytes: field is XFS_ILOG_DEXT for an extent list,
 * XFS_ILOG_DBROOT for a B+tree root in long form, or XFS_ILOG_DDATA for
 * local data, of its exact length (the caller pads the region to four
 * bytes).
 */
int
xfs_log_encode_inode_fork(unsigned char *p, size_t capacity, uint64_t ino,
    uint64_t block, unsigned blocks, unsigned offset, unsigned field, unsigned bytes)
{
        if (capacity < XFS_LOG_INODE_FORMAT || ino == 0 || blocks == 0 ||
            offset >= blocks * XFS_LOG_BASIC || bytes > UINT16_MAX ||
            (field != XFS_ILOG_DEXT && field != XFS_ILOG_DDATA && field != XFS_ILOG_DBROOT))
                return -1;
        for (unsigned i = 0; i < XFS_LOG_INODE_FORMAT; i++)
                p[i] = 0;
        log_store_le32(p, XFS_LI_INODE | ((bytes != 0 ? 3u : 2u) << 16));
        log_store_le32(p + 4, XFS_ILOG_CORE | (bytes != 0 ? field : 0));
        p[10] = (unsigned char)bytes;
        p[11] = (unsigned char)(bytes >> 8);
        log_store_le32(p + 16, (uint32_t)ino);
        log_store_le32(p + 20, (uint32_t)(ino >> 32));
        log_store_le32(p + 40, (uint32_t)block);
        log_store_le32(p + 44, (uint32_t)(block >> 32));
        log_store_le32(p + 48, blocks);
        log_store_le32(p + 52, offset);
        return XFS_LOG_INODE_FORMAT;
}

/* Emit a Linux 64-bit intent for blocks detached by this checkpoint. */
int
xfs_log_encode_efi(unsigned char *p, size_t capacity, uint64_t id,
    const struct xfs_log_free_extent *extents, uint32_t count)
{
        if (extents == NULL || count == 0 || count > (XFS_LOG_MAXDATA - 16) / 16)
                return -1;
        unsigned bytes = 16 + count * 16;

        if (bytes > capacity)
                return -1;
        log_store_le32(p, XFS_LI_EFI | (1u << 16));
        log_store_le32(p + 4, count);
        log_store_le32(p + 8, (uint32_t)id);
        log_store_le32(p + 12, (uint32_t)(id >> 32));
        for (uint32_t i = 0; i < count; i++) {
                unsigned char *dst = p + 16 + i * 16;

                log_store_le32(dst, (uint32_t)extents[i].fsb);
                log_store_le32(dst + 4, (uint32_t)(extents[i].fsb >> 32));
                log_store_le32(dst + 8, extents[i].blocks);
                log_store_le32(dst + 12, 0);
        }
        return (int)bytes;
}

/* Emit the Linux 64-bit completion for a decoded 32-bit or 64-bit intent. */
int
xfs_log_encode_efd(unsigned char *p, size_t capacity, const struct xfs_log_extent_item *item)
{
        const unsigned char *extent = item->extents;
        unsigned bytes;

        if (extent == NULL || item->count == 0 ||
            (item->stride != 12 && item->stride != 16) ||
            item->count > (XFS_LOG_MAXDATA - 16) / 16)
                return -1;
        bytes = 16 + item->count * 16;
        if (bytes > capacity)
                return -1;
        log_store_le32(p, XFS_LI_EFD | (1u << 16));
        log_store_le32(p + 4, item->count);
        log_store_le32(p + 8, (uint32_t)item->id);
        log_store_le32(p + 12, (uint32_t)(item->id >> 32));
        for (uint32_t i = 0; i < item->count; i++, extent += item->stride) {
                unsigned char *dst = p + 16 + i * 16;

                for (unsigned j = 0; j < 12; j++)
                        dst[j] = extent[j];
                log_store_le32(dst + 12, 0);
        }
        return (int)bytes;
}

/* A core-only inode item. */
int
xfs_log_encode_inode(unsigned char *p, size_t capacity, uint64_t ino,
    uint64_t block, unsigned blocks, unsigned offset)
{
        return xfs_log_encode_inode_extents(p, capacity, ino, block, blocks, offset, 0);
}

/*
 * The format of a buffer item that logs only some 128-byte chunks of a
 * buffer of at most 32 chunks: bit i of map marks chunk i. Each run of
 * marked chunks follows as its own vector, in order.
 */
int
xfs_log_encode_buffer_chunks(unsigned char *p, size_t capacity, uint64_t block,
    unsigned sectors, unsigned type, uint32_t map)
{
        unsigned chunks = sectors * (XFS_LOG_BASIC / XFS_BUF_CHUNK), runs = 0;

        if (sectors == 0 || chunks > 32 || map == 0 ||
            (chunks < 32 && (map >> chunks) != 0) ||
            (type != 0 && (type < XFS_BLFT_BTREE || type > XFS_BLFT_SB)) ||
            capacity < XFS_BUF_FORMAT_BYTES(sectors * XFS_LOG_BASIC))
                return -1;
        for (unsigned i = 0; i < chunks; i++)
                if (((map >> i) & 1) != 0 && (i == 0 || ((map >> (i - 1)) & 1) == 0))
                        runs++;
        log_store_le32(p, XFS_LI_BUF | ((1u + runs) << 16));
        log_store_le32(p + 4, (sectors << 16) | (type << XFS_BLFT_SHIFT));
        log_store_le32(p + 8, (uint32_t)block);
        log_store_le32(p + 12, (uint32_t)(block >> 32));
        log_store_le32(p + 16, 1);
        log_store_le32(p + 20, map);
        return (int)XFS_BUF_FORMAT_BYTES(sectors * XFS_LOG_BASIC);
}

/*
 * An inode buffer item for one inode's next-unlinked pointer: the cluster
 * of the given basic blocks, with the inode-unlink flag and only the chunk
 * where the inode at byte offset starts marked. Replay takes the four
 * pointer bytes from that chunk. The chunk follows as a second vector.
 */
int
xfs_log_encode_inode_link(unsigned char *p, size_t capacity, uint64_t block,
    unsigned sectors, unsigned offset)
{
        unsigned chunks = sectors * (XFS_LOG_BASIC / XFS_BUF_CHUNK);
        unsigned words = (chunks + 31) / 32, bit = offset / XFS_BUF_CHUNK;
        unsigned bytes = XFS_BUF_FORMAT_BYTES(sectors * XFS_LOG_BASIC);

        if (sectors == 0 || sectors > XFS_BUF_MAX_BYTES / XFS_LOG_BASIC ||
            offset % XFS_BUF_CHUNK != 0 || bit >= chunks || capacity < bytes)
                return -1;
        log_store_le32(p, XFS_LI_BUF | (2u << 16));
        log_store_le32(p + 4, (sectors << 16) | XFS_BLF_INODE_BUF);
        log_store_le32(p + 8, (uint32_t)block);
        log_store_le32(p + 12, (uint32_t)(block >> 32));
        log_store_le32(p + 16, words);
        for (unsigned i = 0; i < words; i++)
                log_store_le32(p + 20 + i * 4, i == bit / 32 ? UINT32_C(1) << (bit % 32) : 0);
        return (int)bytes;
}
