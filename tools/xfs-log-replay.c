/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* XFS V4 metadata in a private, disposable image. */
#define _POSIX_C_SOURCE 200809L

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fs/xfs/xfs_format.h"
#include "xfs-log-replay.h"

#define XFS_BUF_MAP_WORDS       (XFS_BUF_MAX_BYTES / XFS_BUF_CHUNK / 32)
#define CANCEL_BUCKETS          64

#define XFS_NULL_AGINO          UINT32_MAX
#define XFS_BMAP_MAGIC          0x424d4150u
#define XFS_BMAP_LONG_HEADER    24u
#define XFS_BMAP_ROOT_HEADER    4u
#define XFS_BMAP_SLOT_BYTES     8u
#define XFS_BMAP_MAX_LEVEL      8u

struct replay_fork {
        unsigned bytes, ptr_offset, ptr_bytes;
};

struct replay_item {
        struct replay_item *next, *cancel_next;
        uint64_t block;
        unsigned sectors;
        int cancelled;
        int inode_links;
        int skip;
        unsigned type;
        union {
                uint32_t map[XFS_BUF_MAP_WORDS];
                struct {
                        unsigned offset, split;
                        uint16_t flushiter;
                        struct replay_fork data, attr;
                } inode;
        } payload;
        unsigned char data[];
};

struct xfs_replay_tx {
        struct xfs_replay_tx *next;
        struct replay_item *items;
};

struct replay_ag {
        unsigned char *agi;
        uint64_t sector;
        uint32_t blocks;
};

static int
dirty_bit(const struct replay_item *buf, unsigned bit)
{
        return (buf->payload.map[bit / 32] >> (bit % 32)) & 1;
}

static unsigned
buffer_chunks(unsigned sectors)
{
        return sectors * (XFS_LOG_BASIC / XFS_BUF_CHUNK);
}

static int
valid_destination(const struct xfs_replay *rp, uint64_t block, unsigned sectors)
{
        return sectors != 0 && sectors <= XFS_BUF_MAX_BYTES / XFS_LOG_BASIC &&
            block < rp->fs_sectors && sectors <= rp->fs_sectors - block &&
            block % rp->sector_step == 0 && sectors % rp->sector_step == 0 &&
            (block + sectors <= rp->log_sector ||
                block >= rp->log_sector + rp->log_sectors);
}

static int
valid_inode_geometry(const struct xfs_replay *rp)
{
        return rp->inode_size >= 256 && rp->inode_size <= 2048 &&
            rp->inop_shift >= 1 && rp->inop_shift <= 4 &&
            (rp->inode_size << rp->inop_shift) == XFS_BLOCK_SIZE;
}

static void
check_inode_buffer(const struct xfs_replay *rp, uint64_t block,
    unsigned sectors, uint32_t tid)
{
        uint64_t ag_sectors = (uint64_t)rp->ag_blocks *
            (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        uint64_t ag_offset = block % ag_sectors;

        if (!valid_inode_geometry(rp) ||
            block * XFS_LOG_BASIC % rp->inode_size != 0 ||
            sectors * XFS_LOG_BASIC % rp->inode_size != 0 ||
            ag_offset < 4 * rp->sector_step || sectors > ag_sectors - ag_offset)
                errx(1, "invalid inode buffer destination in checkpoint %" PRIx32,
                    tid);
}

static struct replay_item *
decode_buffer(const struct xfs_replay *rp, uint32_t tid,
    const struct xfs_log_region **region)
{
        const unsigned char *p = (*region)->bytes;
        size_t length = (*region)->length;
        struct replay_item *buf;
        unsigned regions, flags, type, sectors, chunks, words, dirty = 0;
        unsigned bit = 0, copied = 0;
        uint64_t block;
        int cancelled;

        if (length < 20)
                errx(1, "short buffer format in checkpoint %" PRIx32, tid);
        regions = xfs_le16(p + 2);
        flags = xfs_le16(p + 4);
        cancelled = (flags & XFS_BLF_CANCEL) != 0;
        type = flags >> XFS_BLFT_SHIFT;
        sectors = xfs_le16(p + 6);
        block = xfs_le64(p + 8);
        words = xfs_le32(p + 16);
        chunks = buffer_chunks(sectors);
        if ((flags & ((1u << XFS_BLFT_SHIFT) - 1) &
                ~(XFS_BLF_CANCEL | XFS_BLF_INODE_BUF)) != 0 ||
            ((flags & XFS_BLF_INODE_BUF) != 0 && type != 0 &&
                type != XFS_BLFT_DINO) || type > XFS_BLFT_SB ||
            (type != 0 && type < XFS_BLFT_BTREE))
                errx(1, "unsupported buffer flags %#x in checkpoint %" PRIx32,
                    flags, tid);
        if (!valid_destination(rp, block, sectors))
                errx(1, "invalid buffer destination in checkpoint %" PRIx32, tid);
        if (!cancelled && (type == XFS_BLFT_DINO || (flags & XFS_BLF_INODE_BUF)))
                check_inode_buffer(rp, block, sectors, tid);
        if (words != (chunks + 31) / 32 || length != 20 + (size_t)words * 4)
                errx(1, "invalid buffer map size in checkpoint %" PRIx32, tid);
        for (unsigned i = 0; i < words * 32; i++) {
                unsigned marked = (xfs_le32(p + 20 + (i / 32) * 4) >> (i % 32)) & 1;

                if (marked && i >= chunks)
                        errx(1, "dirty bitmap exceeds buffer in checkpoint %" PRIx32,
                            tid);
                dirty += marked;
        }
        if ((cancelled && (regions != 1 || dirty != 0)) ||
            (!cancelled && (regions < 2 || dirty == 0)))
                errx(1, "invalid buffer item in checkpoint %" PRIx32, tid);

        buf = calloc(1, sizeof(*buf) + (size_t)dirty * XFS_BUF_CHUNK);
        if (buf == NULL)
                err(1, "allocate replay buffer");
        buf->type = XFS_LI_BUF;
        buf->block = block;
        buf->sectors = sectors;
        buf->cancelled = cancelled;
        buf->inode_links = (flags & XFS_BLF_INODE_BUF) != 0;
        for (unsigned i = 0; i < words; i++)
                buf->payload.map[i] = xfs_le32(p + 20 + i * 4);

        *region = (*region)->next;
        for (unsigned i = 1; i < regions; i++) {
                const struct xfs_log_region *run = *region;
                unsigned count;

                if (run == NULL || run->length == 0 ||
                    run->length % XFS_BUF_CHUNK != 0 ||
                    run->length / XFS_BUF_CHUNK > dirty - copied)
                        errx(1, "invalid buffer data region in checkpoint %" PRIx32,
                            tid);
                count = (unsigned)(run->length / XFS_BUF_CHUNK);
                while (bit < chunks && !dirty_bit(buf, bit))
                        bit++;
                if (count > chunks - bit)
                        errx(1, "buffer data exceeds bitmap in checkpoint %" PRIx32,
                            tid);
                for (unsigned j = 0; j < count; j++) {
                        const unsigned char *chunk = run->bytes + j * XFS_BUF_CHUNK;

                        if (!dirty_bit(buf, bit + j))
                                errx(1, "buffer data spans a bitmap gap in checkpoint %"
                                    PRIx32, tid);
                        if (type == XFS_BLFT_DINO && !buf->inode_links &&
                            (bit + j) * XFS_BUF_CHUNK % rp->inode_size == 0 &&
                            (xfs_be16(chunk) != XFS_INODE_MAGIC || chunk[4] != 2))
                                errx(1, "invalid logged inode allocation in checkpoint %"
                                    PRIx32, tid);
                }
                memcpy(buf->data + (size_t)copied * XFS_BUF_CHUNK, run->bytes,
                    run->length);
                bit += count;
                copied += count;
                *region = run->next;
        }
        if (copied != dirty)
                errx(1, "missing dirty buffer data in checkpoint %" PRIx32, tid);
        return buf;
}

/* Inode numbers encode an allocation group and a slot within the group. */
static int
inode_address(const struct xfs_replay *rp, uint64_t ino, uint64_t *address)
{
        unsigned shift = rp->ag_shift + rp->inop_shift;
        uint64_t ag, slot;

        if (ino == 0 || !valid_inode_geometry(rp))
                return 0;
        ag = ino >> shift;
        slot = ino & ((UINT64_C(1) << shift) - 1);
        if (ag >= rp->ag_count || slot >= (uint64_t)rp->ag_blocks << rp->inop_shift)
                return 0;
        *address = ag * rp->ag_blocks * XFS_BLOCK_SIZE + slot * rp->inode_size;
        return 1;
}

static int
valid_bmap_child(const struct xfs_replay *rp, uint64_t fsb)
{
        unsigned sectors = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        uint64_t ag = fsb >> rp->ag_shift;
        uint64_t agb = fsb & ((UINT64_C(1) << rp->ag_shift) - 1);

        return ag < rp->ag_count && agb < rp->ag_blocks &&
            agb * sectors >= 4 * rp->sector_step &&
            valid_destination(rp, (ag * rp->ag_blocks + agb) * sectors,
                sectors);
}

static struct replay_fork
decode_bmap_root(const struct xfs_replay *rp, uint32_t tid,
    const unsigned char *src, unsigned bytes, unsigned capacity,
    unsigned char *dst)
{
        const unsigned char *keys, *ptrs;
        unsigned level, count, src_slots, dst_slots;
        uint64_t prev = 0;
        struct replay_fork fork;

        if (bytes < XFS_BMAP_LONG_HEADER || capacity < XFS_BMAP_ROOT_HEADER ||
            (bytes - XFS_BMAP_LONG_HEADER) % (2 * XFS_BMAP_SLOT_BYTES) != 0)
                goto bad;
        level = xfs_be16(src + 4);
        count = xfs_be16(src + 6);
        src_slots = (bytes - XFS_BMAP_LONG_HEADER) / (2 * XFS_BMAP_SLOT_BYTES);
        dst_slots = (capacity - XFS_BMAP_ROOT_HEADER) / (2 * XFS_BMAP_SLOT_BYTES);
        if (xfs_be32(src) != XFS_BMAP_MAGIC || level == 0 ||
            level > XFS_BMAP_MAX_LEVEL || count == 0 ||
            count > src_slots || count > dst_slots ||
            xfs_be64(src + 8) != UINT64_MAX || xfs_be64(src + 16) != UINT64_MAX)
                goto bad;

        /* Each pointer array starts after all available key slots. */
        keys = src + XFS_BMAP_LONG_HEADER;
        ptrs = keys + src_slots * XFS_BMAP_SLOT_BYTES;
        for (unsigned i = 0; i < count; i++) {
                unsigned off = i * XFS_BMAP_SLOT_BYTES;
                uint64_t key = xfs_be64(keys + off);

                if (key >= (UINT64_C(1) << 54) || (i != 0 && key <= prev) ||
                    !valid_bmap_child(rp, xfs_be64(ptrs + off)))
                        goto bad;
                prev = key;
        }
        fork.ptr_bytes = count * XFS_BMAP_SLOT_BYTES;
        fork.ptr_offset = XFS_BMAP_ROOT_HEADER + dst_slots * XFS_BMAP_SLOT_BYTES;
        fork.bytes = XFS_BMAP_ROOT_HEADER + fork.ptr_bytes;
        memcpy(dst, src + 4, XFS_BMAP_ROOT_HEADER);
        memcpy(dst + XFS_BMAP_ROOT_HEADER, keys, fork.ptr_bytes);
        memcpy(dst + fork.ptr_offset, ptrs, fork.ptr_bytes);
        return fork;

bad:
        errx(1, "invalid inode B+tree root in checkpoint %" PRIx32, tid);
}

static struct replay_fork
fork_region(const struct xfs_replay *rp, const struct xfs_log_region **region,
    uint32_t tid, unsigned bytes, unsigned format, unsigned expected,
    unsigned capacity, unsigned char *dst)
{
        const struct xfs_log_region *r = *region;
        unsigned padded = (bytes + 3u) & ~3u;

        if (format != expected || bytes == 0 || r == NULL ||
            r->length != padded || (format != XFS_FORK_BTREE && padded > capacity))
                errx(1, "invalid inode fork region in checkpoint %" PRIx32, tid);
        *region = r->next;
        if (format == XFS_FORK_BTREE)
                return decode_bmap_root(rp, tid, r->bytes, bytes, capacity, dst);
        memcpy(dst, r->bytes, padded);
        return (struct replay_fork){ .bytes = padded };
}

static struct replay_item *
decode_inode(const struct xfs_replay *rp, uint32_t tid,
    const struct xfs_log_region **region)
{
        const struct xfs_log_region *format = *region;
        const struct xfs_log_region *core = format->next;
        const unsigned char *p = format->bytes, *d;
        struct replay_item *item;
        uint64_t ino, address, block, size, blocks;
        unsigned fields, regions, df, af, sectors, offset, split, capacity;
        unsigned dbytes, abytes, data_format, attr_format;
        mode_t mode;

        if (format->length != 56 || core == NULL ||
            core->length != XFS_DINODE_CORE)
                errx(1, "invalid V2 inode log descriptor in checkpoint %" PRIx32,
                    tid);
        fields = xfs_le32(p + 4);
        regions = xfs_le16(p + 2);
        af = fields & XFS_ILOG_ATTR;
        df = fields & XFS_ILOG_DATA;
        dbytes = xfs_le16(p + 10);
        abytes = xfs_le16(p + 8);
        if ((fields & ~(XFS_ILOG_CORE | XFS_ILOG_DATA | XFS_ILOG_ATTR)) != 0 ||
            (fields & XFS_ILOG_CORE) == 0 ||
            (df & (df - 1)) != 0 || (af & (af - 1)) != 0 ||
            regions != 2u + (df != 0) + (af != 0) ||
            (df == 0 && dbytes != 0) || (af == 0 && abytes != 0))
                errx(1, "unsupported inode log fields %#x in checkpoint %" PRIx32,
                    fields, tid);

        ino = xfs_le64(p + 16);
        block = xfs_le64(p + 40);
        sectors = xfs_le32(p + 48);
        offset = xfs_le32(p + 52);
        if (!valid_destination(rp, block, sectors) ||
            !inode_address(rp, ino, &address) ||
            offset % rp->inode_size != 0 || offset > sectors * XFS_LOG_BASIC ||
            rp->inode_size > sectors * XFS_LOG_BASIC - offset ||
            address != block * XFS_LOG_BASIC + offset)
                errx(1, "invalid inode destination in checkpoint %" PRIx32, tid);

        d = core->bytes;
        mode = xfs_le16(d + 2);
        data_format = d[5];
        attr_format = d[83];
        size = xfs_le64(d + 56);
        blocks = xfs_le64(d + 64);
        capacity = rp->inode_size - XFS_INODE_CORE;
        split = d[82] != 0 ? d[82] * 8u : capacity;
        if (xfs_le16(d) != XFS_INODE_MAGIC || d[4] != 2 ||
            (xfs_le16(d + 90) & 1) != 0 || size > INT64_MAX ||
            blocks > rp->fs_sectors / (XFS_BLOCK_SIZE / XFS_LOG_BASIC) ||
            (uint64_t)xfs_le32(d + 76) + xfs_le16(d + 80) > blocks ||
            data_format < XFS_FORK_LOCAL || data_format > XFS_FORK_BTREE ||
            split > capacity || (d[82] != 0 && split == capacity) ||
            (d[82] == 0 && (xfs_le16(d + 80) != 0 || af != 0)) ||
            (d[82] != 0 && (attr_format < XFS_FORK_LOCAL ||
                attr_format > XFS_FORK_BTREE)) ||
            xfs_le32(d + 36) >= 1000000000 || xfs_le32(d + 44) >= 1000000000 ||
            xfs_le32(d + 52) >= 1000000000 ||
            (!S_ISREG(mode) && !S_ISDIR(mode) && !S_ISLNK(mode)) ||
            (data_format == XFS_FORK_LOCAL &&
                (S_ISREG(mode) || size > split || xfs_le32(d + 76) != 0)) ||
            (df == XFS_ILOG_DDATA && dbytes != size) ||
            (df == XFS_ILOG_DEXT && dbytes != (uint64_t)xfs_le32(d + 76) * 16) ||
            (af == XFS_ILOG_AEXT && abytes != xfs_le16(d + 80) * 16u))
                errx(1, "invalid or unsupported V2 inode core in checkpoint %"
                    PRIx32, tid);

        item = calloc(1, sizeof(*item) + rp->inode_size);
        if (item == NULL)
                err(1, "allocate replay inode");
        item->type = XFS_LI_INODE;
        item->block = block;
        item->sectors = sectors;
        item->payload.inode.offset = offset;
        item->payload.inode.split = split;
        item->payload.inode.flushiter = xfs_le16(d + 30);
        xfs_log_inode_core(item->data, d, 0);

        *region = core->next;
        if (df != 0)
                item->payload.inode.data = fork_region(rp, region, tid,
                    dbytes, data_format, df == XFS_ILOG_DBROOT ? XFS_FORK_BTREE :
                    df == XFS_ILOG_DEXT ? XFS_FORK_EXTENTS : XFS_FORK_LOCAL,
                    split, item->data + XFS_INODE_CORE);
        if (af != 0)
                item->payload.inode.attr = fork_region(rp, region, tid,
                    abytes, attr_format, af == XFS_ILOG_ABROOT ? XFS_FORK_BTREE :
                    af == XFS_ILOG_AEXT ? XFS_FORK_EXTENTS : XFS_FORK_LOCAL,
                    capacity - split, item->data + XFS_INODE_CORE + split);
        return item;
}

void
xfs_replay_commit(struct xfs_replay *rp, uint32_t tid,
    const struct xfs_log_region *region)
{
        struct xfs_replay_tx *tx = calloc(1, sizeof(*tx));
        struct replay_item *inodes = NULL, *links = NULL;
        struct replay_item **buffers, **inode_link = &inodes;

        if (tx == NULL)
                err(1, "allocate replay checkpoint");
        buffers = &tx->items;
        while (region != NULL) {
                unsigned type = region->length >= 2 ? xfs_le16(region->bytes) : 0;

                if (type == XFS_LI_BUF) {
                        struct replay_item *buf = decode_buffer(rp, tid, &region);

                        if (buf->inode_links && !buf->cancelled) {
                                buf->next = links;
                                links = buf;
                        } else {
                                *buffers = buf;
                                buffers = &buf->next;
                        }
                } else if (type == XFS_LI_INODE) {
                        *inode_link = decode_inode(rp, tid, &region);
                        inode_link = &(*inode_link)->next;
                } else if (type == XFS_LI_EFI || type == XFS_LI_EFD) {
                        /* The journal scan validates and matches these items. */
                        region = region->next;
                } else {
                        errx(1, "unsupported replay item %#x in checkpoint %" PRIx32,
                            type, tid);
                }
        }
        /* Initialize buffers before inode cores, then apply unlink pointers. */
        *inode_link = links;
        *buffers = inodes;
        tx->next = rp->committed;
        rp->committed = tx;
}

static unsigned
bucket(const struct replay_item *buf)
{
        return (unsigned)((buf->block ^ (buf->block >> 32) ^ buf->sectors) %
            CANCEL_BUCKETS);
}

static void
apply_fork(unsigned char *dst, const unsigned char *src, struct replay_fork fork)
{
        memcpy(dst, src, fork.bytes);
        if (fork.ptr_bytes != 0)
                memcpy(dst + fork.ptr_offset, src + fork.ptr_offset, fork.ptr_bytes);
}

static int
apply_inode(const struct replay_item *item, unsigned char *image)
{
        unsigned char *dst = image + item->block * XFS_LOG_BASIC +
            item->payload.inode.offset;
        uint16_t home = xfs_be16(dst + 30), logged = item->payload.inode.flushiter;
        unsigned split = item->payload.inode.split;

        if (xfs_be16(dst) != XFS_INODE_MAGIC || dst[4] != 2)
                errx(1, "inode target is uninitialized or has an unsupported version");
        if (logged < home && !(home == UINT16_MAX && logged < UINT16_MAX / 2))
                return 0;
        memcpy(dst, item->data, XFS_DINODE_CORE);
        /* The unlinked-list pointer belongs to inode buffer replay. */
        apply_fork(dst + XFS_INODE_CORE, item->data + XFS_INODE_CORE,
            item->payload.inode.data);
        apply_fork(dst + XFS_INODE_CORE + split, item->data + XFS_INODE_CORE + split,
            item->payload.inode.attr);
        return 1;
}

static void
apply_inode_link(const struct xfs_replay *rp, const struct replay_item *buf,
    unsigned offset, unsigned char *home, const unsigned char *logged)
{
        uint64_t ag_sectors = (uint64_t)rp->ag_blocks *
            (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        uint64_t ag_start = buf->block - buf->block % ag_sectors;
        uint64_t ag_bytes = (rp->fs_sectors - ag_start < ag_sectors ?
            rp->fs_sectors - ag_start : ag_sectors) * XFS_LOG_BASIC;
        uint64_t agino = ((buf->block - ag_start) * XFS_LOG_BASIC + offset) /
            rp->inode_size;
        uint32_t next = xfs_be32(logged + XFS_DINODE_CORE);
        uint64_t next_byte = (uint64_t)next * rp->inode_size;

        if (xfs_be16(home) != XFS_INODE_MAGIC || home[4] != 2)
                errx(1, "unsupported or uninitialized inode buffer target");
        if (next != XFS_NULL_AGINO &&
            (next == agino ||
                next_byte < 4 * rp->sector_step * XFS_LOG_BASIC ||
                next_byte >= ag_bytes))
                errx(1, "invalid next unlinked inode in buffer at sector %" PRIu64,
                    buf->block);
        memcpy(home + XFS_DINODE_CORE, logged + XFS_DINODE_CORE, sizeof(next));
}

static void
apply_buffer(const struct xfs_replay *rp, const struct replay_item *buf,
    unsigned char *image)
{
        unsigned char *dst = image + buf->block * XFS_LOG_BASIC;
        const unsigned char *src = buf->data;

        for (unsigned i = 0; i < buffer_chunks(buf->sectors); i++) {
                unsigned offset = i * XFS_BUF_CHUNK;

                if (!dirty_bit(buf, i))
                        continue;
                if (!buf->inode_links)
                        memcpy(dst + offset, src, XFS_BUF_CHUNK);
                else if (offset % rp->inode_size == 0)
                        apply_inode_link(rp, buf, offset, dst + offset, src);
                src += XFS_BUF_CHUNK;
        }
}

/*
 * In reverse commit order, any cancellation already seen suppresses
 * earlier writes to the exact buffer. Cancellations within the same
 * checkpoint also suppress its writes. Publication uses commit order.
 */
void
xfs_replay_apply(struct xfs_replay *rp, unsigned char *image)
{
        struct replay_item *cancel[CANCEL_BUCKETS] = { 0 };
        struct xfs_replay_tx *forward = NULL;
        uint64_t applied = 0, suppressed = 0, inodes = 0, newer = 0;

        while (rp->committed != NULL) {
                struct xfs_replay_tx *tx = rp->committed;

                rp->committed = tx->next;
                for (struct replay_item *b = tx->items; b != NULL; b = b->next) {
                        if (b->cancelled) {
                                unsigned slot = bucket(b);

                                b->cancel_next = cancel[slot];
                                cancel[slot] = b;
                        }
                }
                for (struct replay_item *b = tx->items; b != NULL; b = b->next) {
                        if (b->cancelled)
                                continue;
                        for (const struct replay_item *c = cancel[bucket(b)];
                            c != NULL; c = c->cancel_next) {
                                if (b->block == c->block && b->sectors == c->sectors) {
                                        b->skip = 1;
                                        break;
                                }
                        }
                }
                tx->next = forward;
                forward = tx;
        }

        while (forward != NULL) {
                struct xfs_replay_tx *tx = forward;

                forward = tx->next;
                while (tx->items != NULL) {
                        struct replay_item *b = tx->items;

                        tx->items = b->next;
                        if (b->skip) {
                                suppressed++;
                        } else if (b->type == XFS_LI_INODE) {
                                if (apply_inode(b, image))
                                        inodes++;
                                else
                                        newer++;
                        } else if (!b->cancelled) {
                                apply_buffer(rp, b, image);
                                applied++;
                        }
                        free(b);
                }
                free(tx);
        }
        printf("replay: applied=%" PRIu64 " suppressed=%" PRIu64 "\n",
            applied, suppressed);
        if (inodes != 0 || newer != 0)
                printf("replay inodes: applied=%" PRIu64 " newer-home=%" PRIu64
                    "\n", inodes, newer);
}

int
xfs_valid_extent(const struct xfs_replay *rp, uint64_t fsb, uint32_t blocks)
{
        uint64_t ag = fsb >> rp->ag_shift;
        uint64_t agb = fsb & ((UINT64_C(1) << rp->ag_shift) - 1);
        unsigned sectors = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        uint64_t first, length = (uint64_t)blocks * sectors;

        if (ag >= rp->ag_count || agb >= rp->ag_blocks || blocks == 0 ||
            blocks > rp->ag_blocks - agb || agb * sectors < 4 * rp->sector_step)
                return 0;
        first = (ag * rp->ag_blocks + agb) * sectors;
        return first < rp->fs_sectors && length <= rp->fs_sectors - first &&
            (first + length <= rp->log_sector ||
                first >= rp->log_sector + rp->log_sectors);
}

static unsigned char *
ag_block(const struct xfs_replay *rp, const struct replay_ag *ag,
    unsigned char *image, uint32_t agb)
{
        unsigned sectors = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        uint64_t offset = (uint64_t)agb * sectors;

        if (agb >= ag->blocks || offset < 4 * rp->sector_step ||
            !valid_destination(rp, ag->sector + offset, sectors))
                return NULL;
        return image + (ag->sector + offset) * XFS_LOG_BASIC;
}

static unsigned char *
orphan_record(const struct xfs_replay *rp, const struct replay_ag *ag,
    unsigned char *image, uint32_t agino)
{
        uint32_t block = xfs_be32(ag->agi + 20);
        unsigned depth = xfs_be32(ag->agi + 24);

        if (depth > 8)
                return NULL;
        while (depth != 0) {
                unsigned char *p = ag_block(rp, ag, image, block);
                enum xfs_inobt_result result;

                if (p == NULL)
                        return NULL;
                result = xfs_inobt_lookup(p, --depth, rp->inop_shift,
                    ag->blocks, agino, &block);
                if (result != XFS_INOBT_CHILD)
                        return result == XFS_INOBT_ALLOCATED ? p + block : NULL;
        }
        return NULL;
}

static int
contains_internal_inode(const unsigned char *image, uint64_t first, unsigned count)
{
        /* Root directory, realtime bitmap and summary, user and group quota. */
        static const unsigned offsets[] = { 56, 64, 72, 160, 168 };

        for (unsigned i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
                uint64_t ino = xfs_be64(image + offsets[i]);

                if (ino != UINT64_MAX && ino >= first && ino - first < count)
                        return 1;
        }
        return 0;
}

static unsigned
free_inode_bits(uint64_t mask)
{
        unsigned bits = 0;

        for (; mask; mask &= mask - 1)
                bits++;
        return bits;
}

struct inode_tree_scan {
        const struct replay_ag *ag;
        const struct xfs_replay *rp;
        unsigned char *image, *record, *leaf, *keys[8];
        unsigned char *nodes[8];
        unsigned slots[8];
        uint32_t prev[8], right[8], first, chunk_block, chunk_blocks;
        uint64_t end, count, avail;
};

static void
scan_inode_tree(struct inode_tree_scan *scan, uint32_t block, unsigned level,
    unsigned char *parent_key)
{
        unsigned char *p = ag_block(scan->rp, scan->ag, scan->image, block);
        unsigned max = (XFS_BLOCK_SIZE - 16) / (level ? 8 : 16);
        unsigned n;

        if (p == NULL || xfs_be32(p) != XFS_IBT_MAGIC || xfs_be16(p + 4) != level ||
            (block >= scan->chunk_block && block - scan->chunk_block < scan->chunk_blocks))
                errx(1, "invalid inode tree block during chunk removal");
        n = xfs_be16(p + 6);
        if (n == 0 || n > max || (parent_key && n < max / 2) ||
            (parent_key && xfs_be32(parent_key) != xfs_be32(p + 16)) ||
            xfs_be32(p + 8) != scan->prev[level] ||
            (scan->prev[level] != UINT32_MAX && scan->right[level] != block))
                errx(1, "invalid inode tree keys, occupancy or sibling chain");
        scan->prev[level] = block;
        scan->right[level] = xfs_be32(p + 12);
        if (parent_key && xfs_be32(parent_key) == scan->first)
                scan->keys[level] = parent_key;
        for (unsigned i = 0; i < n; i++) {
                if (level) {
                        uint32_t child = xfs_be32(p + 16 + (max + i) * 4);

                        int found = scan->leaf != NULL;

                        scan_inode_tree(scan, child, level - 1, p + 16 + i * 4);
                        if (!found && scan->leaf) {
                                scan->nodes[level] = p;
                                scan->slots[level - 1] = i;
                        }
                        continue;
                }
                unsigned char *r = p + 16 + i * 16;
                uint32_t start = xfs_be32(r);
                unsigned bits = free_inode_bits(xfs_be64(r + 8));
                unsigned per_block = 1u << scan->rp->inop_shift;

                if (start < scan->end || start % per_block ||
                    (uint64_t)start + 64 > (uint64_t)scan->ag->blocks * per_block ||
                    bits != xfs_be32(r + 4))
                        errx(1, "inconsistent inode chunk in tree");
                scan->end = (uint64_t)start + 64;
                scan->count += 64;
                scan->avail += bits;
                if (r == scan->record)
                        scan->leaf = p;
        }
}

static unsigned char *
inode_node_ptrs(unsigned char *node)
{
        return node + 16 + ((XFS_BLOCK_SIZE - 16) / 8) * 4;
}

/* A leaf carries records, while internal nodes carry separate key and pointer arrays. */
static void
move_inode_entries(unsigned char *dst, unsigned to, unsigned char *src,
    unsigned from, unsigned n, unsigned level)
{
        unsigned width = level ? 4 : 16;

        memmove(dst + 16 + to * width, src + 16 + from * width, n * width);
        if (level)
                memmove(inode_node_ptrs(dst) + to * 4,
                    inode_node_ptrs(src) + from * 4, n * 4);
}

static void
refill_inode_node(struct inode_tree_scan *scan, unsigned level, unsigned depth)
{
        unsigned char *node = scan->nodes[level], *parent;
        unsigned n = xfs_be16(node + 6);
        unsigned minimum = (XFS_BLOCK_SIZE - 16) / (level ? 8 : 16) / 2;
        unsigned slot = scan->slots[level], children;
        unsigned char *ptrs;

        if (level + 1 == depth || n >= minimum)
                return;
        parent = scan->nodes[level + 1];
        children = xfs_be16(parent + 6);
        ptrs = inode_node_ptrs(parent);
        for (int direction = -1; direction <= 1; direction += 2) {
                if ((direction < 0 && slot == 0) ||
                    (direction > 0 && slot + 1 == children))
                        continue;
                unsigned adjacent = direction < 0 ? slot - 1 : slot + 1;
                uint32_t block = xfs_be32(ptrs + adjacent * 4);
                unsigned char *donor = ag_block(scan->rp, scan->ag, scan->image, block);
                unsigned count = xfs_be16(donor + 6);

                if (count <= minimum)
                        continue;
                if (direction < 0) {
                        move_inode_entries(node, 1, node, 0, n, level);
                        move_inode_entries(node, 0, donor, count - 1, 1, level);
                        store_be32(parent + 16 + slot * 4, xfs_be32(node + 16));
                } else {
                        move_inode_entries(node, n, donor, 0, 1, level);
                        move_inode_entries(donor, 0, donor, 1, count - 1, level);
                        store_be32(parent + 16 + adjacent * 4, xfs_be32(donor + 16));
                }
                store_be32(donor + 4, level << 16 | (count - 1));
                store_be32(node + 4, level << 16 | (n + 1));
                return;
        }

        if (children < 2)
                errx(1, "underfull inode tree node has no sibling under its parent");
        unsigned right = slot ? slot : 1;
        uint32_t left_block = xfs_be32(ptrs + (right - 1) * 4);
        uint32_t right_block = xfs_be32(ptrs + right * 4);
        unsigned char *left = ag_block(scan->rp, scan->ag, scan->image, left_block);
        unsigned char *removed = ag_block(scan->rp, scan->ag, scan->image, right_block);
        unsigned count = xfs_be16(left + 6), moved = xfs_be16(removed + 6);
        uint32_t next = xfs_be32(removed + 12);
        uint64_t base = (uint64_t)xfs_be32(scan->ag->agi + 8) << scan->rp->ag_shift;

        move_inode_entries(left, count, removed, 0, moved, level);
        store_be32(left + 4, level << 16 | (count + moved));
        store_be32(left + 12, next);
        if (next != UINT32_MAX) {
                unsigned char *neighbor = ag_block(scan->rp, scan->ag, scan->image, next);

                store_be32(neighbor + 8, left_block);
        }
        if (level + 2 == depth && children == 2) {
                uint32_t old_root = xfs_be32(scan->ag->agi + 20);

                store_be32(scan->ag->agi + 20, left_block);
                store_be32(scan->ag->agi + 24, depth - 1);
                xfs_replay_free_extent(scan->rp, scan->image, base | old_root, 1);
        } else {
                move_inode_entries(parent, right, parent, right + 1,
                    children - right - 1, level + 1);
                store_be32(parent + 4, (level + 1) << 16 | (children - 1));
                refill_inode_node(scan, level + 1, depth);
        }
        xfs_replay_free_extent(scan->rp, scan->image, base | right_block, 1);
}

static void
release_chunk(const struct xfs_replay *rp, const struct replay_ag *ag,
    unsigned char *image, unsigned char *record)
{
        uint32_t first = xfs_be32(record), depth = xfs_be32(ag->agi + 24);
        uint64_t agbase = (uint64_t)xfs_be32(ag->agi + 8) << rp->ag_shift;
        uint64_t first_ino = (agbase << rp->inop_shift) | first;
        struct inode_tree_scan scan = { .rp = rp, .ag = ag, .image = image,
            .record = record, .first = first, .chunk_block = first >> rp->inop_shift,
            .chunk_blocks = 64u >> rp->inop_shift };
        uint64_t fsb = agbase | scan.chunk_block;

        memset(scan.prev, 0xff, sizeof(scan.prev));
        scan_inode_tree(&scan, xfs_be32(ag->agi + 20), depth - 1, NULL);
        for (unsigned level = 0; level < depth; level++)
                if (scan.right[level] != UINT32_MAX)
                        errx(1, "unterminated inode tree sibling chain");
        if (!scan.leaf || scan.count != xfs_be32(ag->agi + 16) ||
            scan.avail != xfs_be32(ag->agi + 28) ||
            !xfs_valid_extent(rp, fsb, scan.chunk_blocks))
                errx(1, "invalid inode chunk geometry or counts");
        unsigned char *root = scan.leaf;
        unsigned n = xfs_be16(root + 6);

        if (contains_internal_inode(image, first_ino, 64))
                errx(1, "internal inode in reclaimable chunk");
        memmove(record, record + 16, (size_t)(root + 16 * n - record));
        store_be32(root + 4, n - 1);
        for (unsigned level = 0; level < depth; level++)
                if (scan.keys[level])
                        store_be32(scan.keys[level], xfs_be32(root + 16));
        scan.nodes[0] = scan.leaf;
        refill_inode_node(&scan, 0, depth);
        xfs_replay_free_extent(rp, image, fsb, scan.chunk_blocks);
}

static void
update_inode_counts(unsigned char *image, unsigned char *agi, int release)
{
        uint32_t count = xfs_be32(agi + 16), avail = xfs_be32(agi + 28);
        uint64_t total = xfs_be64(image + 128), free_total = xfs_be64(image + 136);
        unsigned removed = release ? 64 : 0;

        if (avail >= count || count < removed || avail + 1 < removed)
                errx(1, "invalid AGI inode counts during reclaim");
        store_be32(agi + 16, count - removed);
        store_be32(agi + 28, avail + 1 - removed);
        if (xfs_lazy_counts(image))
                return;
        if (free_total >= total || total < removed || free_total + 1 < removed)
                errx(1, "invalid superblock free inode count");
        total -= removed;
        free_total = free_total + 1 - removed;
        store_be32(image + 128, (uint32_t)(total >> 32));
        store_be32(image + 132, (uint32_t)total);
        store_be32(image + 136, (uint32_t)(free_total >> 32));
        store_be32(image + 140, (uint32_t)free_total);
}

struct orphan_range {
        uint64_t fsb;
        uint32_t length;
};

struct orphan_ranges {
        struct orphan_range *ranges;
        size_t used, capacity;
};

struct fork_walk {
        const struct xfs_replay *rp;
        const unsigned char *image;
        xfs_fork_visit visit;
        void *arg;
        uint64_t blocks, max_blocks, logical_end;
        uint64_t prev[XFS_BMAP_MAX_LEVEL], right[XFS_BMAP_MAX_LEVEL];
        uint32_t extents, max_extents;
        int attribute;
};

static void
collect_orphan_range(void *arg, uint64_t fsb, uint32_t length,
    uint64_t logical, enum xfs_fork_block kind)
{
        struct orphan_ranges *list = arg;

        (void)logical;
        (void)kind;
        if (list->used == list->capacity) {
                size_t capacity = list->capacity ? list->capacity * 2 : 16;

                if (capacity <= list->capacity || capacity > SIZE_MAX / sizeof(*list->ranges))
                        errx(1, "unlinked inode extent list too large");
                struct orphan_range *ranges = realloc(list->ranges,
                    capacity * sizeof(*ranges));

                if (ranges == NULL)
                        err(1, "allocate unlinked inode extent list");
                list->ranges = ranges;
                list->capacity = capacity;
        }
        list->ranges[list->used++] = (struct orphan_range){ fsb, length };
}

static void
visit_fork_range(struct fork_walk *fork, uint64_t fsb, uint32_t length,
    uint64_t logical, enum xfs_fork_block kind)
{
        if (length > fork->max_blocks - fork->blocks ||
            !xfs_valid_extent(fork->rp, fsb, length))
                errx(1, "invalid inode extent or block count");
        fork->blocks += length;
        fork->visit(fork->arg, fsb, length, logical, kind);
}

static void
walk_fork_extents(struct fork_walk *fork, const unsigned char *entry,
    unsigned count)
{
        if (count > fork->max_extents - fork->extents)
                errx(1, "unlinked inode extent count disagrees with fork");
        fork->extents += count;
        for (unsigned i = 0; i < count; i++, entry += 16) {
                uint64_t hi = xfs_be64(entry), lo = xfs_be64(entry + 8);
                uint64_t logical = (hi & (UINT64_MAX >> 1)) >> 9;
                uint64_t fsb = ((hi & 511) << 43) | (lo >> 21);
                uint32_t length = lo & 0x1fffff;

                if ((fork->attribute && hi >> 63) || logical < fork->logical_end ||
                    logical + length > (UINT64_C(1) << 54))
                        errx(1, "invalid unlinked inode extent ordering");
                fork->logical_end = logical + length;
                enum xfs_fork_block kind = fork->attribute ? XFS_FORK_METADATA :
                    hi >> 63 ? XFS_FORK_UNWRITTEN : XFS_FORK_DATA;

                visit_fork_range(fork, fsb, length, logical, kind);
        }
}

static void
walk_fork_bmap(struct fork_walk *fork, uint64_t fsb, unsigned level,
    uint64_t key)
{
        const struct xfs_replay *rp = fork->rp;
        unsigned max = (XFS_BLOCK_SIZE - XFS_BMAP_LONG_HEADER) / 16;

        visit_fork_range(fork, fsb, 1, 0, XFS_FORK_METADATA);
        uint64_t disk_block = (fsb >> rp->ag_shift) * rp->ag_blocks +
            (fsb & ((UINT64_C(1) << rp->ag_shift) - 1));
        const unsigned char *p = fork->image + disk_block * XFS_BLOCK_SIZE;
        const unsigned char *keys = p + XFS_BMAP_LONG_HEADER;
        unsigned count = xfs_be16(p + 6);

        if (xfs_be32(p) != XFS_BMAP_MAGIC || xfs_be16(p + 4) != level ||
            count == 0 || count > max || key < fork->logical_end ||
            xfs_be64(p + 8) != fork->prev[level] ||
            (fork->prev[level] != UINT64_MAX && fork->right[level] != fsb))
                errx(1, "invalid unlinked inode B+tree block or siblings");
        fork->prev[level] = fsb;
        fork->right[level] = xfs_be64(p + 16);
        if (level == 0) {
                if (((xfs_be64(keys) & (UINT64_MAX >> 1)) >> 9) != key)
                        errx(1, "unlinked inode B+tree leaf key mismatch");
                walk_fork_extents(fork, keys, count);
                return;
        }
        if (xfs_be64(keys) != key)
                errx(1, "unlinked inode B+tree node key mismatch");
        const unsigned char *ptrs = keys + max * 8;

        for (unsigned i = 0; i < count; i++)
                walk_fork_bmap(fork, xfs_be64(ptrs + 8 * i), level - 1,
                    xfs_be64(keys + 8 * i));
}

static int
by_orphan_block(const void *a, const void *b)
{
        const struct orphan_range *left = a, *right = b;

        return (left->fsb > right->fsb) - (left->fsb < right->fsb);
}

static void
check_short_attrs(const unsigned char *p, unsigned capacity)
{
        unsigned size, offset = 4;

        if (capacity < 4)
                errx(1, "invalid unlinked inode short-form attribute size");
        size = xfs_be16(p);
        if (size < 4 || size > capacity)
                errx(1, "invalid unlinked inode short-form attribute size");
        for (unsigned i = 0; i < p[2]; i++) {
                const unsigned char *entry = p + offset;

                if (size - offset < 3 || entry[0] == 0 ||
                    (unsigned)entry[0] + entry[1] > size - offset - 3 ||
                    memchr(entry + 3, 0, entry[0]) != NULL)
                        errx(1, "invalid unlinked inode short-form attribute entry");
                offset += 3u + entry[0] + entry[1];
        }
        if (offset != size)
                errx(1, "unlinked inode short-form attribute count disagrees with size");
}

static void
walk_fork_map(struct fork_walk *fork, const unsigned char *data,
    unsigned capacity, unsigned format, uint32_t extents)
{
        fork->extents = 0;
        fork->max_extents = extents;
        fork->logical_end = 0;
        if (format == XFS_FORK_EXTENTS) {
                if (extents > capacity / 16)
                        errx(1, "unlinked inode extent list exceeds its fork");
                walk_fork_extents(fork, data, extents);
        } else {
                if (capacity < XFS_BMAP_ROOT_HEADER)
                        errx(1, "truncated unlinked inode B+tree root");
                unsigned depth = xfs_be16(data), count = xfs_be16(data + 2);
                unsigned max = (capacity - XFS_BMAP_ROOT_HEADER) / 16;
                const unsigned char *keys = data + XFS_BMAP_ROOT_HEADER;
                const unsigned char *ptrs = keys + max * 8;

                if (depth == 0 || depth > XFS_BMAP_MAX_LEVEL || count == 0 || count > max)
                        errx(1, "invalid unlinked inode B+tree root");
                memset(fork->prev, 0xff, sizeof(fork->prev));
                for (unsigned i = 0; i < count; i++)
                        walk_fork_bmap(fork, xfs_be64(ptrs + 8 * i), depth - 1,
                            xfs_be64(keys + 8 * i));
                for (unsigned i = 0; i < depth; i++)
                        if (fork->right[i] != UINT64_MAX)
                                errx(1, "unterminated unlinked inode B+tree sibling chain");
        }
        if (fork->extents != extents)
                errx(1, "unlinked inode extent count disagrees with fork");
}

static void
check_orphan_symlink(const unsigned char *inode, unsigned capacity)
{
        const unsigned char *data = inode + XFS_INODE_CORE;
        uint64_t size = xfs_be64(inode + 56);
        uint32_t extents = xfs_be32(inode + 76);

        if (size == 0 || size > 1024)
                errx(1, "invalid unlinked symlink size");
        if (inode[5] == XFS_FORK_LOCAL) {
                if (extents != 0 || size > capacity ||
                    memchr(data, 0, (size_t)size) != NULL)
                        errx(1, "invalid unlinked inline symlink");
                return;
        }

        /* V4 stores a remote target in one raw block with 4 KiB geometry. */
        if (inode[5] != XFS_FORK_EXTENTS || extents != 1 || capacity < 16 ||
            xfs_be64(data) >> 9 || (xfs_be64(data + 8) & 0x1fffff) != 1)
                errx(1, "invalid unlinked remote symlink mapping");
}

static uint64_t
orphan_block_dir_parent(const struct xfs_replay *rp, const unsigned char *image,
    const unsigned char *inode, unsigned capacity, uint64_t ino)
{
        const unsigned char *map = inode + XFS_INODE_CORE;
        uint64_t fsb, block, parent = 0;
        unsigned dot = 0, dotdot = 0;

        if (inode[5] != XFS_FORK_EXTENTS || capacity < 16 ||
            xfs_be64(inode + 56) != XFS_BLOCK_SIZE || image[192] != 0 ||
            xfs_be32(inode + 76) != 1 || xfs_be64(map) >> 9 ||
            (xfs_be64(map + 8) & 0x1fffff) != 1)
                errx(1, "unsupported unlinked block directory mapping");
        fsb = ((xfs_be64(map) & 511) << 43) | (xfs_be64(map + 8) >> 21);
        if (!xfs_valid_extent(rp, fsb, 1))
                errx(1, "invalid unlinked directory block");
        block = (fsb >> rp->ag_shift) * rp->ag_blocks +
            (fsb & ((UINT64_C(1) << rp->ag_shift) - 1));
        const unsigned char *data = image + block * XFS_BLOCK_SIZE;
        unsigned count = xfs_be32(data + XFS_BLOCK_SIZE - 8);
        unsigned stale = xfs_be32(data + XFS_BLOCK_SIZE - 4);

        /* Dot and dot-dot occupy 16 bytes each, with or without a file type. */
        if (xfs_be32(data) != 0x58443242u ||
            count > (XFS_BLOCK_SIZE - 8 - 48) / 8 || stale > count ||
            count - stale != 2)
                errx(1, "invalid or nonempty unlinked block directory");
        unsigned end = XFS_BLOCK_SIZE - 8 - count * 8;

        for (unsigned at = 16; at < end;) {
                const unsigned char *entry = data + at;
                unsigned bytes;

                if (end - at < 8)
                        errx(1, "truncated unlinked directory record");
                if (xfs_be16(entry) == UINT16_MAX) {
                        bytes = xfs_be16(entry + 2);
                } else {
                        bytes = 16;
                        if (end - at < bytes || entry[9] != '.')
                                errx(1, "unexpected entry in unlinked block directory");
                        if (entry[8] == 1 && !dot && xfs_be64(entry) == ino) {
                                dot = at;
                        } else if (entry[8] == 2 && entry[10] == '.' && !dotdot) {
                                dotdot = at;
                                parent = xfs_be64(entry);
                        } else {
                                errx(1, "unexpected entry in unlinked block directory");
                        }
                }
                if (bytes < 8 || bytes % 8 || bytes > end - at ||
                    xfs_be16(entry + bytes - 2) != at)
                        errx(1, "invalid unlinked directory record length or tag");
                at += bytes;
        }
        unsigned indexed = 0;

        for (unsigned i = 0; i < count; i++) {
                const unsigned char *leaf = data + end + i * 8;
                uint32_t offset = xfs_be32(leaf + 4);

                if (offset == 0)
                        continue;
                if (dot != 0 && offset == dot / 8 && xfs_be32(leaf) == '.')
                        indexed |= 1;
                else if (dotdot != 0 && offset == dotdot / 8 &&
                    xfs_be32(leaf) == (('.' << 7) ^ '.'))
                        indexed |= 2;
                else
                        errx(1, "invalid index in unlinked block directory");
        }
        if (indexed != 3)
                errx(1, "missing dot entries in unlinked block directory");
        return parent;
}

static void
check_orphan_directory(const struct xfs_replay *rp, const unsigned char *image,
    const unsigned char *inode, unsigned capacity, uint64_t ino)
{
        const unsigned char *data = inode + XFS_INODE_CORE;
        uint64_t size = xfs_be64(inode + 56), parent, address;
        unsigned width;

        if (inode[5] == XFS_FORK_LOCAL) {
                if (xfs_be32(inode + 76) != 0 || size < 6 || size > capacity ||
                    data[0] != 0 || data[1] > 1)
                        errx(1, "unlinked directory is not empty short form");
                width = data[1] ? 8 : 4;
                if (size != 2 + width)
                        errx(1, "invalid unlinked short-form directory size");
                parent = width == 8 ? xfs_be64(data + 2) : xfs_be32(data + 2);
                if (width == 8 && parent <= UINT32_MAX)
                        errx(1, "invalid unlinked short-form directory parent");
        } else {
                parent = orphan_block_dir_parent(rp, image, inode, capacity, ino);
        }
        if (parent == ino || !inode_address(rp, parent, &address) ||
            address >= rp->fs_sectors * XFS_LOG_BASIC)
                errx(1, "invalid unlinked directory parent");
}

void
xfs_walk_inode_forks(const struct xfs_replay *rp, const unsigned char *image,
    const unsigned char *p, xfs_fork_visit visit, void *arg)
{
        const unsigned char *data = p + XFS_INODE_CORE;
        unsigned capacity = rp->inode_size - XFS_INODE_CORE;
        unsigned split = p[82] ? p[82] * 8u : capacity;
        uint32_t extents = xfs_be32(p + 76), attr = xfs_be16(p + 80);
        uint64_t size = xfs_be64(p + 56);
        unsigned type = xfs_be16(p + 2) & 0170000;
        struct fork_walk fork = { .rp = rp, .image = image, .visit = visit,
            .arg = arg, .max_blocks = xfs_be64(p + 64) };

        if (size > INT64_MAX || (xfs_be16(p + 90) & XFS_DIFLAG_REALTIME) ||
            (p[82] && split >= capacity) || (!p[82] && attr != 0))
                errx(1, "invalid inode fork geometry");
        switch (type) {
        case 0040000:
        case 0100000:
        case 0120000:
                if (p[5] == XFS_FORK_LOCAL) {
                        if (type == 0100000 || extents != 0 || size > split)
                                errx(1, "invalid local inode data fork");
                } else if (p[5] == XFS_FORK_EXTENTS ||
                    (p[5] == XFS_FORK_BTREE && extents != 0)) {
                        walk_fork_map(&fork, data, split, p[5], extents);
                } else {
                        errx(1, "invalid inode data fork format");
                }
                break;
        case 0010000:
        case 0020000:
        case 0060000:
        case 0140000:
                if (p[5] != XFS_FORK_DEV || size != 0 || extents != 0 || split < 4)
                        errx(1, "invalid special inode data fork");
                break;
        default:
                errx(1, "invalid inode file type");
        }
        if (p[82]) {
                if (p[83] == XFS_FORK_LOCAL && attr == 0) {
                        check_short_attrs(data + split, capacity - split);
                } else if (p[83] == XFS_FORK_EXTENTS ||
                    (p[83] == XFS_FORK_BTREE && attr != 0)) {
                        fork.attribute = 1;
                        walk_fork_map(&fork, data + split, capacity - split, p[83], attr);
                } else {
                        errx(1, "invalid inode attribute fork format");
                }
        }
        if (fork.blocks != fork.max_blocks)
                errx(1, "inode block count disagrees with forks");
}

static void
free_orphan_forks(const struct xfs_replay *rp, unsigned char *image,
    const unsigned char *p, uint64_t chunk_fsb)
{
        struct orphan_ranges list = { 0 };

        xfs_walk_inode_forks(rp, image, p, collect_orphan_range, &list);
        if (list.used != 0)
                qsort(list.ranges, list.used, sizeof(*list.ranges), by_orphan_block);
        uint64_t end = 0, chunk_end = chunk_fsb + (64u >> rp->inop_shift);

        for (size_t i = 0; i < list.used; i++) {
                struct orphan_range range = list.ranges[i];

                if (range.fsb < end ||
                    (range.fsb < chunk_end && range.fsb + range.length > chunk_fsb))
                        errx(1, "overlapping unlinked inode blocks or inode chunk");
                end = range.fsb + range.length;
        }
        for (size_t i = 0; i < list.used; i++)
                xfs_replay_free_extent(rp, image, list.ranges[i].fsb, list.ranges[i].length);
        free(list.ranges);
}

static void
reclaim_inode(const struct xfs_replay *rp, const struct replay_ag *ag,
    unsigned char *image, unsigned char *p, unsigned char *record, uint32_t agino)
{
        uint64_t bitmap = xfs_be64(record + 8);
        unsigned capacity = rp->inode_size - XFS_INODE_CORE;
        unsigned split = p[82] ? p[82] * 8u : capacity;
        uint32_t first = xfs_be32(record);
        uint32_t free_count = xfs_be32(record + 4);
        unsigned mode = xfs_be16(p + 2);

        if ((!S_ISREG(mode) && !S_ISLNK(mode) && !S_ISDIR(mode)) ||
            (S_ISREG(mode) && p[5] != XFS_FORK_EXTENTS && p[5] != XFS_FORK_BTREE) ||
            xfs_be16(p + 90) != 0 ||
            ((!p[82] || p[83] == XFS_FORK_LOCAL) && xfs_be16(p + 80) != 0) ||
            (p[82] && (split >= capacity || p[83] < XFS_FORK_LOCAL ||
                p[83] > XFS_FORK_BTREE)))
                errx(1, "unsupported unlinked inode forks or flags");
        if (first % (1u << rp->inop_shift) != 0 || free_inode_bits(bitmap) != free_count)
                errx(1, "invalid inode chunk alignment or free count");
        uint64_t agbase = (uint64_t)xfs_be32(ag->agi + 8) << rp->ag_shift;
        uint64_t chunk_fsb = agbase | (first >> rp->inop_shift);

        if (S_ISLNK(mode))
                check_orphan_symlink(p, split);
        if (S_ISDIR(mode))
                check_orphan_directory(rp, image, p, split,
                    (agbase << rp->inop_shift) | agino);
        free_orphan_forks(rp, image, p, chunk_fsb);

        if (free_count == 63) {
                release_chunk(rp, ag, image, record);
        } else {
                bitmap |= UINT64_C(1) << (agino - first);
                store_be32(record + 4, free_count + 1);
                store_be32(record + 8, (uint32_t)(bitmap >> 32));
                store_be32(record + 12, (uint32_t)bitmap);
        }
        update_inode_counts(image, ag->agi, free_count == 63);
        if (free_count == 63)
                return;
        /* Inline objects retain their old size in the free inode. */
        if (p[5] != XFS_FORK_LOCAL)
                memset(p + 56, 0, 8);
        p[2] = p[3] = 0;
        p[5] = XFS_FORK_EXTENTS;
        if (++p[31] == 0)
                p[30]++;
        memset(p + 64, 0, 18);
        if (p[82])
                p[83] = XFS_FORK_EXTENTS;
        p[82] = 0;
        store_be32(p + 92, xfs_be32(p + 92) + 1);
        store_be32(p + XFS_DINODE_CORE, XFS_NULL_AGINO);
}

static uint64_t
walk_unlinked_chain(const struct xfs_replay *rp, const struct replay_ag *ag,
    unsigned char *image, uint32_t agno, unsigned bucket, uint32_t agino, int reclaim)
{
        uint32_t anchor = agino;
        uint64_t span = 1, steps = 0, found = 0;

        while (agino != XFS_NULL_AGINO) {
                unsigned char *p = ag_block(rp, ag, image,
                    agino >> rp->inop_shift);

                unsigned char *record;
                uint32_t next;
                uint64_t ino = ((uint64_t)agno << (rp->ag_shift + rp->inop_shift)) | agino;

                if (p == NULL || agino % XFS_AGI_BUCKETS != bucket)
                        errx(1, "invalid unlinked inode %u in AG %u bucket %u",
                            agino, agno, bucket);
                p += (agino & ((1u << rp->inop_shift) - 1)) * rp->inode_size;
                if (xfs_be16(p) != XFS_INODE_MAGIC || p[4] != 2 ||
                    xfs_be16(p + 2) == 0 || xfs_be32(p + 16) != 0)
                        errx(1, "invalid unlinked inode core for inode %u in AG %u",
                            agino, agno);
                record = orphan_record(rp, ag, image, agino);
                if (record == NULL)
                        errx(1, "inode B+tree does not allocate unlinked inode %u in AG %u",
                            agino, agno);
                found++;
                next = xfs_be32(p + XFS_DINODE_CORE);
                if (reclaim) {
                        if (contains_internal_inode(image, ino, 1))
                                errx(1, "internal inode on unlinked list");
                        reclaim_inode(rp, ag, image, p, record, agino);
                }
                agino = next;

                /* Detect cycles in constant space with one read per step. */
                if (agino != XFS_NULL_AGINO && agino == anchor)
                        errx(1, "cycle in unlinked chain in AG %u bucket %u",
                            agno, bucket);
                if (++steps == span) {
                        anchor = agino;
                        span *= 2;
                        steps = 0;
                }
        }
        return found;
}

void
xfs_replay_unlinked(const struct xfs_replay *rp, unsigned char *image, int reclaim)
{
        unsigned sectors = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        uint64_t chains = 0, orphans = 0;

        if (reclaim && xfs_be16(image + 176) != 0)
                errx(1, "unlinked inode reclaim with quota accounting is unsupported");
        if (!valid_inode_geometry(rp))
                errx(1, "invalid inode geometry for unlinked-list check");
        for (uint32_t agno = 0; agno < rp->ag_count; agno++) {
                struct replay_ag ag;
                uint64_t remaining, agi_sector;
                uint32_t count, free_count;
                uint64_t found = 0;

                ag.sector = (uint64_t)agno * rp->ag_blocks * sectors;
                remaining = (rp->fs_sectors - ag.sector) / sectors;
                ag.blocks = remaining < rp->ag_blocks ? (uint32_t)remaining :
                    rp->ag_blocks;
                agi_sector = ag.sector + 2 * rp->sector_step;
                if ((uint64_t)ag.blocks * sectors < 4 * rp->sector_step ||
                    !valid_destination(rp, agi_sector, rp->sector_step))
                        errx(1, "invalid AGI location in allocation group %u", agno);
                ag.agi = image + agi_sector * XFS_LOG_BASIC;
                count = xfs_be32(ag.agi + 16);
                free_count = xfs_be32(ag.agi + 28);
                if (xfs_be32(ag.agi) != XFS_AGI_MAGIC || xfs_be32(ag.agi + 4) != 1 ||
                    xfs_be32(ag.agi + 8) != agno || xfs_be32(ag.agi + 12) != ag.blocks ||
                    count > ((uint64_t)ag.blocks << rp->inop_shift) || free_count > count)
                        errx(1, "invalid AGI header or inode counts in allocation group %u",
                            agno);

                for (unsigned bucket = 0; bucket < XFS_AGI_BUCKETS; bucket++) {
                        uint32_t agino = xfs_be32(ag.agi + XFS_AGI_UNLINK + 4 * bucket);

                        if (agino == XFS_NULL_AGINO)
                                continue;
                        chains++;
                        found += walk_unlinked_chain(rp, &ag, image, agno, bucket, agino, reclaim);
                        if (reclaim)
                                store_be32(ag.agi + XFS_AGI_UNLINK + 4 * bucket,
                                    XFS_NULL_AGINO);
                }
                if (found > count - free_count)
                        errx(1, "unlinked inode count exceeds allocated inodes in AG %u",
                            agno);
                orphans += found;
        }
        printf("%s: chains=%" PRIu64 " inodes=%" PRIu64 "\n",
            reclaim ? "reclaimed" : "unlinked", chains, orphans);
}

void
xfs_replay_final_counts(const struct xfs_replay *rp, unsigned char *image)
{
        const unsigned sectors = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        const uint64_t blocks = rp->fs_sectors / sectors;
        uint64_t inodes = 0, free_inodes = 0, free_blocks = 0;
        const unsigned offsets[] = { 128, 136, 144 };

        /* The orphan pass already validated every AGI and drained its buckets. */
        for (uint32_t agno = 0; agno < rp->ag_count; agno++) {
                uint64_t base = (uint64_t)agno * rp->ag_blocks;
                uint32_t length = blocks - base < rp->ag_blocks ?
                    (uint32_t)(blocks - base) : rp->ag_blocks;
                const unsigned char *agf = image +
                    (base * sectors + rp->sector_step) * XFS_LOG_BASIC;
                const unsigned char *agi = agf + rp->sector_step * XFS_LOG_BASIC;
                uint32_t fl = xfs_be32(agf + 48), free = xfs_be32(agf + 52);
                uint64_t ag_free = (uint64_t)free + fl + xfs_be32(agf + 60);

                if (xfs_be32(agf) != 0x58414746u || xfs_be32(agf + 4) != 1 ||
                    xfs_be32(agf + 8) != agno || xfs_be32(agf + 12) != length ||
                    fl > rp->sector_step * XFS_LOG_BASIC / 4 || ag_free > length ||
                    xfs_be32(agf + 56) > free)
                        errx(1, "invalid final free-space counters in AG %u", agno);
                inodes += xfs_be32(agi + 16);
                free_inodes += xfs_be32(agi + 28);
                free_blocks += ag_free;
        }
        if (!xfs_lazy_counts(image)) {
                if (xfs_be64(image + 128) != inodes ||
                    xfs_be64(image + 136) != free_inodes ||
                    xfs_be64(image + 144) > blocks)
                        errx(1, "inconsistent eager superblock counters after recovery");
                return;
        }
        const uint64_t counts[] = { inodes, free_inodes, free_blocks };

        for (unsigned i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
                store_be32(image + offsets[i], (uint32_t)(counts[i] >> 32));
                store_be32(image + offsets[i] + 4, (uint32_t)counts[i]);
        }
}

static int
save_image(int fd, const unsigned char *image, size_t size)
{
        static const unsigned char zero[64 * 1024];
        size_t pos = 0;

        while (pos < size) {
                size_t n = size - pos < sizeof(zero) ? size - pos : sizeof(zero);

                if (memcmp(image + pos, zero, n) != 0) {
                        size_t done = 0;

                        while (done < n) {
                                ssize_t written = pwrite(fd, image + pos + done,
                                    n - done, (off_t)(pos + done));
                                if (written < 0 && errno == EINTR)
                                        continue;
                                if (written <= 0) {
                                        if (written == 0)
                                                errno = EIO;
                                        return -1;
                                }
                                done += (size_t)written;
                        }
                }
                pos += n;
        }
        if (ftruncate(fd, (off_t)size) != 0)
                return -1;
        return fsync(fd);
}

void
xfs_replay_save(const char *path, const unsigned char *image, size_t size)
{
        static const char suffix[] = ".xfs-test.XXXXXX";
        size_t length = strlen(path);
        char *temp;
        int fd, error;

        if (length > SIZE_MAX - sizeof(suffix))
                errx(1, "output pathname too long");
        temp = malloc(length + sizeof(suffix));
        if (temp == NULL)
                err(1, "allocate output pathname");
        memcpy(temp, path, length);
        memcpy(temp + length, suffix, sizeof(suffix));
        fd = mkstemp(temp);
        if (fd < 0)
                err(1, "%s", temp);

        error = save_image(fd, image, size) == 0 ? 0 : errno;
        if (close(fd) != 0 && error == 0)
                error = errno;
        if (error == 0 && link(temp, path) != 0)
                error = errno;
        if (unlink(temp) != 0 && error == 0)
                error = errno;
        free(temp);
        if (error != 0) {
                errno = error;
                err(1, "%s", path);
        }
}
