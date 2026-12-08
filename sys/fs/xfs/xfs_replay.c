/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* Stage V4 journal redo and prepare deferred extent-free checkpoints. */
#include <sys/blkdev.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/stat.h>
#include <sys/systm.h>

#include "fs/xfs/xfs.h"

#define REPLAY_BUCKETS 128
#define NULL_AGINO UINT32_MAX
#define AGF_MAGIC 0x58414746u
#define BMAP_MAGIC 0x424d4150u
#define BMAP_LONG_HEADER 24
#define BMAP_ROOT_HEADER 4
#define BMAP_MAX_LEVEL 8
#define INOBT_HEADER 16
#define INOBT_RECORD 16
#define INOBT_LEAF_MAX ((XFS_BLOCK_SIZE - INOBT_HEADER) / INOBT_RECORD)
#define INOBT_NODE_MAX ((XFS_BLOCK_SIZE - INOBT_HEADER) / 8)
#define INOBT_NODE_MIN (INOBT_NODE_MAX / 2)
#define INOBT_MAX_DEPTH 8
#define FREE_FORMAT_SIZE 24
#define FREE_BUFFER_OVERHEAD (2 * XFS_LOG_OP_SIZE + FREE_FORMAT_SIZE)

struct buffer_cancel {
        struct buffer_cancel *next;
        uint64_t block, checkpoint;
        unsigned sectors;
};

struct active_intent {
        struct active_intent *next;
        uint64_t id;
        int selected;                   /* completed by the batch being built */
        size_t extent_bytes;
        uint32_t count;
        unsigned stride;
        unsigned char extents[];
};

struct replay_sector {
        struct replay_sector *next;
        uint64_t block;
        unsigned freed_inodes;
        unsigned char data[];
};

struct xfs_replay_buffers {
        struct replay_sector *sectors;
        struct xfs_recovery_write *writes;
        size_t count;
        unsigned sector_size;
};

struct orphan_afterimage {
        struct orphan_afterimage *next;
        uint64_t block;
        unsigned size, type;
        int cancelled;
        unsigned char format[XFS_BUF_FORMAT_BYTES(XFS_BUF_MAX_BYTES)];
        unsigned char data[];
};

struct xfs_replay_orphans {
        struct orphan_afterimage *images;
        struct xfs_log_vector *vectors;
        struct xfs_log_free_extent *extents;
        struct xfs_log_free_extent *retired;
        struct xfs_log_region *intent;
        size_t buffer_vectors, payload, extent_count, extent_capacity;
        size_t retired_count, retired_capacity;
        uint64_t reclaimed, released_chunks;
        int moved_inode_records;
};

struct unlinked_inode {
        uint64_t inode_block, record_block;
        unsigned inode_offset, bucket;
        uint32_t agino, next;
};

struct buffer_scan {
        const struct xfs_recovery *r;
        struct buffer_cancel *cancel[REPLAY_BUCKETS];
        struct active_intent *intent[REPLAY_BUCKETS];
        size_t pending;
        struct replay_sector *staged[REPLAY_BUCKETS];
        const struct xfs_replay_orphans *orphan_preflight;
        struct xfs_replay_orphans *retire_cancel_plan;
        uint64_t checkpoint;
        size_t count;
        int collect_cancels, keep_extents;
};

static int cancel_retired_buffer(struct buffer_scan *, uint64_t, unsigned);

static unsigned
hash_block(uint64_t block)
{
        return (unsigned)((block ^ (block >> 32) ^ (block >> 10)) % REPLAY_BUCKETS);
}

static int
remember_cancel(struct buffer_scan *s, uint64_t block, unsigned sectors)
{
        unsigned slot = hash_block(block);
        struct buffer_cancel *c;

        for (c = s->cancel[slot]; c != NULL; c = c->next) {
                if (c->block == block && c->sectors == sectors) {
                        c->checkpoint = s->checkpoint;
                        return 0;
                }
        }
        c = kmem_alloc(sizeof(*c), KM_NOSLEEP);
        if (c == NULL)
                return ENOMEM;
        c->block = block;
        c->sectors = sectors;
        c->checkpoint = s->checkpoint;
        c->next = s->cancel[slot];
        s->cancel[slot] = c;
        return 0;
}

static int
is_cancelled(const struct buffer_scan *s, uint64_t block, unsigned sectors)
{
        for (const struct buffer_cancel *c = s->cancel[hash_block(block)];
            c != NULL; c = c->next)
                if (c->block == block && c->sectors == sectors)
                        return c->checkpoint >= s->checkpoint;
        return 0;
}

static struct replay_sector *
find_sector(const struct buffer_scan *s, uint64_t block)
{
        struct replay_sector *p = s->staged[hash_block(block)];

        while (p != NULL && p->block != block)
                p = p->next;
        return p;
}

static int
get_sector(struct buffer_scan *s, uint64_t block, unsigned offset,
    unsigned char **out)
{
        struct blkdev *dev = s->r->dev;
        unsigned size = s->r->log_sector_step * dev->bd_secsize;
        unsigned step = size / XFS_LOG_BASIC;
        unsigned bytes = offset % size;
        uint64_t sector = block + (offset / size) * step;
        unsigned slot = hash_block(sector);
        struct replay_sector *p = find_sector(s, sector);

        if (p == NULL) {
                p = kmem_alloc(sizeof(*p) + size, KM_NOSLEEP);
                if (p == NULL)
                        return ENOMEM;
                int error = blkdev_read(dev, sector / (dev->bd_secsize / XFS_LOG_BASIC),
                    p->data, size / dev->bd_secsize);

                if (error != 0) {
                        kmem_free(p, sizeof(*p) + size);
                        return error;
                }
                p->block = sector;
                p->freed_inodes = 0;
                p->next = s->staged[slot];
                s->staged[slot] = p;
                s->count++;
        }
        *out = p->data + bytes;
        return 0;
}

static int
stage_bytes(struct buffer_scan *s, uint64_t block, unsigned offset,
    const unsigned char *src, unsigned length)
{
        unsigned size = s->r->log_sector_step * s->r->dev->bd_secsize;

        while (length != 0) {
                unsigned chunk = size - offset % size;
                unsigned char *dst;
                int error = get_sector(s, block, offset, &dst);

                if (error != 0)
                        return error;
                if (chunk > length)
                        chunk = length;
                memcpy(dst, src, chunk);
                length -= chunk;
                offset += chunk;
                src += chunk;
        }
        return 0;
}

static uint64_t
volume_basic_blocks(const struct xfs_recovery *r)
{
        return r->blocks * (r->dev->bd_secsize / XFS_LOG_BASIC);
}

static int
valid_destination(const struct xfs_recovery *r, uint64_t block, uint32_t sectors)
{
        const unsigned device_step = r->dev->bd_secsize / XFS_LOG_BASIC;
        const unsigned step = r->log_sector_step * device_step;
        const uint64_t limit = volume_basic_blocks(r);
        const uint64_t log = r->log_first * device_step;
        const uint64_t log_end = log + r->log_sectors * device_step;

        return sectors != 0 && sectors <= XFS_BUF_MAX_BYTES / XFS_LOG_BASIC &&
            block < limit && sectors <= limit - block && block % step == 0 &&
            sectors % step == 0 && (block >= log_end || block + sectors <= log);
}

static int
stage_inode_link(struct buffer_scan *s, uint64_t block, unsigned offset,
    const unsigned char *data)
{
        const struct xfs_recovery *r = s->r;
        uint64_t ag_sectors = (uint64_t)r->ag_blocks * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        uint64_t ag = block - block % ag_sectors;
        uint64_t remain = volume_basic_blocks(r) - ag;
        uint64_t agino = ((block - ag) * XFS_LOG_BASIC + offset) / r->inode_size;
        uint32_t next = xfs_be32(data + XFS_DINODE_CORE);
        uint64_t next_bytes = (uint64_t)next * r->inode_size;
        unsigned char *home;
        int error;

        if (remain < ag_sectors)
                ag_sectors = remain;
        if (next != NULL_AGINO && (next == agino ||
            next_bytes < 4u * r->log_sector_step * r->dev->bd_secsize ||
            next_bytes >= ag_sectors * XFS_LOG_BASIC))
                return EIO;
        error = get_sector(s, block, offset, &home);
        if (error != 0)
                return error;
        if (xfs_be16(home) != XFS_INODE_MAGIC || home[4] != 2)
                return EIO;
        memcpy(home + XFS_DINODE_CORE, data + XFS_DINODE_CORE, 4);
        return 0;
}

static int
chunk_marked(const unsigned char *map, unsigned bit)
{
        return (xfs_le32(map + bit / 32 * 4) >> (bit % 32)) & 1;
}

static int
stage_buffer(struct buffer_scan *s, const struct xfs_log_region **cursor)
{
        const struct xfs_log_region *r = *cursor;
        const unsigned char *p = r->bytes;
        unsigned flags, type, vectors, sectors, words, chunks;
        uint64_t block;
        unsigned marked = 0, bit = 0, copied = 0;
        int cancelled, apply, links;

        if (r->length < 20)
                return EIO;
        vectors = xfs_le16(p + 2);
        flags = xfs_le16(p + 4);
        type = flags >> XFS_BLFT_SHIFT;
        sectors = xfs_le16(p + 6);
        block = xfs_le64(p + 8);
        words = xfs_le32(p + 16);
        chunks = sectors * (XFS_LOG_BASIC / XFS_BUF_CHUNK);
        cancelled = (flags & XFS_BLF_CANCEL) != 0;
        if ((flags & ((1u << XFS_BLFT_SHIFT) - 1) &
                ~(XFS_BLF_CANCEL | XFS_BLF_INODE_BUF)) != 0 ||
            type > XFS_BLFT_SB || (type != 0 && type < XFS_BLFT_BTREE) ||
            ((flags & XFS_BLF_INODE_BUF) && type != 0 && type != XFS_BLFT_DINO))
                return EOPNOTSUPP;
        if (!valid_destination(s->r, block, sectors) ||
            words != (chunks + 31) / 32 || r->length != 20 + words * 4u)
                return EIO;
        links = (flags & XFS_BLF_INODE_BUF) != 0;
        if (!cancelled && (type == XFS_BLFT_DINO || links)) {
                uint64_t ag_sectors = (uint64_t)s->r->ag_blocks *
                    (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
                uint64_t offset = block % ag_sectors;
                unsigned sector_size = s->r->log_sector_step * s->r->dev->bd_secsize;

                if (offset * XFS_LOG_BASIC < 4u * sector_size ||
                    sectors > ag_sectors - offset ||
                    block * XFS_LOG_BASIC % s->r->inode_size ||
                    sectors * XFS_LOG_BASIC % s->r->inode_size)
                        return EIO;
        }
        const unsigned char *map = p + 20;

        for (unsigned i = 0; i < words * 32; i++) {
                if (!chunk_marked(map, i))
                        continue;
                if (i >= chunks)
                        return EIO;
                marked++;
        }
        *cursor = r->next;
        if (cancelled) {
                if (vectors != 1 || marked != 0)
                        return EIO;
                return s->collect_cancels ? remember_cancel(s, block, sectors) : 0;
        }
        if (vectors < 2 || marked == 0)
                return EIO;
        apply = !s->collect_cancels && s->retire_cancel_plan == NULL &&
            !is_cancelled(s, block, sectors);
        for (unsigned i = 1; i < vectors; i++) {
                r = *cursor;
                if (r == NULL || r->length == 0 || r->length % XFS_BUF_CHUNK ||
                    r->length / XFS_BUF_CHUNK > marked - copied)
                        return EIO;
                unsigned count = (unsigned)(r->length / XFS_BUF_CHUNK);

                while (bit < chunks && !chunk_marked(map, bit))
                        bit++;
                if (count > chunks - bit)
                        return EIO;
                for (unsigned j = 0; j < count; j++) {
                        if (!chunk_marked(map, bit + j))
                                return EIO;
                        const unsigned char *chunk = r->bytes + j * XFS_BUF_CHUNK;
                        unsigned offset = (bit + j) * XFS_BUF_CHUNK;
                        int first = offset % s->r->inode_size == 0;

                        if (type == XFS_BLFT_DINO && !links && first &&
                            (xfs_be16(chunk) != XFS_INODE_MAGIC || chunk[4] != 2))
                                return EIO;
                        if (apply && (!links || first)) {
                                int error = links ? stage_inode_link(s, block, offset, chunk) :
                                    stage_bytes(s, block, offset, chunk, XFS_BUF_CHUNK);

                                if (error != 0)
                                        return error;
                        }
                }
                bit += count;
                copied += count;
                *cursor = r->next;
        }
        if (copied != marked)
                return EIO;
        if (s->retire_cancel_plan != NULL && !is_cancelled(s, block, sectors))
                return cancel_retired_buffer(s, block, sectors);
        return 0;
}

struct logged_fork {
        const unsigned char *data, *ptrs;
        unsigned length, ptr_offset, ptr_length;
};

static int
decode_fork(const struct xfs_recovery *r, const struct xfs_log_region **cursor,
    unsigned bytes, unsigned capacity, unsigned format, struct logged_fork *fork)
{
        const struct xfs_log_region *region = *cursor;
        unsigned padded = (bytes + 3u) & ~3u;
        unsigned level, count, src_slots, dst_slots;
        uint64_t previous = 0;
        const unsigned char *data, *keys;

        if (region == NULL || bytes == 0 || region->length != padded)
                return EIO;
        *cursor = region->next;
        data = region->bytes;
        if (format != XFS_BTREE) {
                if (padded > capacity)
                        return EIO;
                fork->data = data;
                fork->length = padded;
                return 0;
        }

        if (bytes < BMAP_LONG_HEADER || capacity < BMAP_ROOT_HEADER ||
            (bytes - BMAP_LONG_HEADER) % 16)
                return EIO;
        level = xfs_be16(data + 4);
        count = xfs_be16(data + 6);
        src_slots = (bytes - BMAP_LONG_HEADER) / 16;
        dst_slots = (capacity - BMAP_ROOT_HEADER) / 16;
        if (xfs_be32(data) != BMAP_MAGIC || level == 0 || level > 8 ||
            count == 0 || count > src_slots || count > dst_slots ||
            xfs_be64(data + 8) != UINT64_MAX || xfs_be64(data + 16) != UINT64_MAX)
                return EIO;
        keys = data + BMAP_LONG_HEADER;
        fork->data = data + 4;
        fork->length = BMAP_ROOT_HEADER;
        fork->ptrs = keys + src_slots * 8;
        fork->ptr_offset = BMAP_ROOT_HEADER + dst_slots * 8;
        fork->ptr_length = count * 8;
        for (unsigned i = 0; i < count; i++) {
                uint64_t key = xfs_be64(keys + i * 8);
                uint64_t fsb = xfs_be64(fork->ptrs + i * 8);
                uint64_t ag = fsb >> r->ag_shift;
                uint64_t agb = fsb & ((UINT64_C(1) << r->ag_shift) - 1);
                unsigned sectors = XFS_BLOCK_SIZE / XFS_LOG_BASIC;

                if (key >= (UINT64_C(1) << 54) || (i != 0 && key <= previous) ||
                    ag >= r->ag_count || agb >= r->ag_blocks ||
                    agb * XFS_BLOCK_SIZE < 4u * r->log_sector_step * r->dev->bd_secsize ||
                    !valid_destination(r, (ag * r->ag_blocks + agb) * sectors, sectors))
                        return EIO;
                previous = key;
        }
        return 0;
}

static int
stage_fork(struct buffer_scan *s, uint64_t block, unsigned offset,
    const struct logged_fork *fork)
{
        int error;

        if (fork->length == 0)
                return 0;
        error = stage_bytes(s, block, offset, fork->data, fork->length);
        if (error == 0 && fork->ptr_length != 0) {
                error = stage_bytes(s, block, offset + BMAP_ROOT_HEADER,
                    fork->data + (BMAP_LONG_HEADER - 4), fork->ptr_length);
                if (error == 0)
                        error = stage_bytes(s, block, offset + fork->ptr_offset,
                            fork->ptrs, fork->ptr_length);
        }
        return error;
}

static void store_be32(unsigned char *, uint32_t);

static int
special_inode_mode(unsigned mode)
{
        return mode == S_IFCHR || mode == S_IFBLK || mode == S_IFIFO || mode == S_IFSOCK;
}

static int
valid_special_fork(unsigned format, unsigned forkoff, uint64_t size, uint32_t extents)
{
        return format == XFS_DEV && forkoff <= 1 && size == 0 && extents == 0;
}

static int
stage_inode(struct buffer_scan *s, const struct xfs_log_region **cursor)
{
        const struct xfs_recovery *r = s->r;
        const struct xfs_log_region *format = *cursor, *core = format->next;
        const unsigned char *p = format->bytes, *d;
        struct logged_fork data = { 0 }, attr = { 0 };
        uint64_t ino, ag, agino, block, size, blocks, home_sector;
        unsigned inblock;
        unsigned fields, df, af, sectors, offset, split, capacity, ibytes, abytes;
        unsigned mode, shift = r->ag_shift + r->inop_shift;
        int error, special;

        if (format->length != 56 || core == NULL || core->length != XFS_DINODE_CORE)
                return EIO;
        fields = xfs_le32(p + 4);
        df = fields & XFS_ILOG_DATA;
        af = fields & XFS_ILOG_ATTR;
        ibytes = xfs_le16(p + 10);
        abytes = xfs_le16(p + 8);
        if ((fields & ~(XFS_ILOG_CORE | XFS_ILOG_DATA | XFS_ILOG_DEV | XFS_ILOG_ATTR)) != 0 ||
            !(fields & XFS_ILOG_CORE) || (df & (df - 1)) || (af & (af - 1)) ||
            xfs_le16(p + 2) != 2u + (df != 0) + (af != 0) ||
            (df == 0 && ibytes != 0) || (af == 0 && abytes != 0))
                return EOPNOTSUPP;
        ino = xfs_le64(p + 16);
        ag = ino >> shift;
        agino = ino & ((UINT64_C(1) << shift) - 1);
        block = xfs_le64(p + 40);
        sectors = xfs_le32(p + 48);
        offset = xfs_le32(p + 52);
        if (!valid_destination(r, block, sectors) || ino == 0 || ag >= r->ag_count ||
            agino >= ((uint64_t)r->ag_blocks << r->inop_shift) ||
            agino * r->inode_size < 4u * r->log_sector_step * r->dev->bd_secsize ||
            offset % r->inode_size || offset > sectors * XFS_LOG_BASIC ||
            r->inode_size > sectors * XFS_LOG_BASIC - offset)
                return EIO;
        inblock = (agino & ((1u << r->inop_shift) - 1)) * r->inode_size;
        home_sector = (ag * r->ag_blocks + (agino >> r->inop_shift)) *
            (XFS_BLOCK_SIZE / XFS_LOG_BASIC) + inblock / XFS_LOG_BASIC;
        if (block + offset / XFS_LOG_BASIC != home_sector ||
            offset % XFS_LOG_BASIC != inblock % XFS_LOG_BASIC)
                return EIO;
        d = core->bytes;
        mode = xfs_le16(d + 2) & S_IFMT;
        special = special_inode_mode(mode);
        size = xfs_le64(d + 56);
        blocks = xfs_le64(d + 64);
        capacity = r->inode_size - XFS_INODE_CORE;
        split = d[82] ? d[82] * 8u : capacity;
        if (xfs_le16(d) != XFS_INODE_MAGIC || d[4] != 2 ||
            (xfs_le16(d + 90) & 1) || size > INT64_MAX ||
            blocks > volume_basic_blocks(r) / (XFS_BLOCK_SIZE / XFS_LOG_BASIC) ||
            (uint64_t)xfs_le32(d + 76) + xfs_le16(d + 80) > blocks ||
            split > capacity ||
            (d[82] && (split == capacity || d[83] < XFS_LOCAL || d[83] > XFS_BTREE)) ||
            (!d[82] && (af || xfs_le16(d + 80))) ||
            (r->format != XFS_LOG_BELKA_LE && (xfs_le32(d + 36) >= 1000000000 ||
                xfs_le32(d + 44) >= 1000000000 || xfs_le32(d + 52) >= 1000000000)) ||
            (size == 0 && (mode == S_IFDIR || mode == S_IFLNK) && xfs_le32(d + 16) != 0) ||
            (d[5] == XFS_LOCAL && (mode == S_IFREG || size > split || xfs_le32(d + 76))) ||
            (df == XFS_ILOG_DDATA && ibytes != size) ||
            (df == XFS_ILOG_DEXT && ibytes != (uint64_t)xfs_le32(d + 76) * 16) ||
            (af == XFS_ILOG_AEXT && abytes != xfs_le16(d + 80) * 16u))
                return EIO;
        if (mode == 0) {
                if (xfs_le16(d + 2) != 0 || fields != XFS_ILOG_CORE || d[5] != XFS_EXTENTS ||
                    xfs_le16(d + 6) != 0 || xfs_le32(d + 16) != 0 || blocks != 0 || d[82] != 0 ||
                    (d[83] != 0 && d[83] != XFS_EXTENTS) || xfs_le16(d + 90) != 0)
                        return EIO;
        } else if (special) {
                if (df != 0 || !valid_special_fork(d[5], d[82], size, xfs_le32(d + 76)))
                        return EIO;
        } else if ((mode != S_IFREG && mode != S_IFDIR && mode != S_IFLNK) ||
            d[5] < XFS_LOCAL || d[5] > XFS_BTREE || (fields & XFS_ILOG_DEV)) {
                return EIO;
        }
        *cursor = core->next;
        if (df != 0) {
                unsigned kind = df == XFS_ILOG_DBROOT ? XFS_BTREE :
                    df == XFS_ILOG_DEXT ? XFS_EXTENTS : XFS_LOCAL;
                if (d[5] != kind)
                        return EIO;
                error = decode_fork(r, cursor, ibytes, split, kind, &data);
                if (error != 0)
                        return error;
        }
        if (af != 0) {
                unsigned kind = af == XFS_ILOG_ABROOT ? XFS_BTREE :
                    af == XFS_ILOG_AEXT ? XFS_EXTENTS : XFS_LOCAL;
                if (d[83] != kind)
                        return EIO;
                error = decode_fork(r, cursor, abytes, capacity - split, kind, &attr);
                if (error != 0)
                        return error;
        }
        if (s->collect_cancels || is_cancelled(s, block, sectors))
                return 0;
        if (s->retire_cancel_plan != NULL)
                return cancel_retired_buffer(s, block, sectors);
        unsigned char *home;

        error = get_sector(s, block, offset, &home);
        if (error != 0)
                return error;
        if (xfs_be16(home) != XFS_INODE_MAGIC || home[4] != 2)
                return EIO;
        unsigned flushed = xfs_be16(home + 30), logged = xfs_le16(d + 30);

        if (logged < flushed && !(flushed == UINT16_MAX && logged < UINT16_MAX / 2))
                return 0;
        xfs_log_inode_core(home, d, r->format == XFS_LOG_BELKA_LE);
        if (mode == 0) {
                unsigned step = r->log_sector_step * (r->dev->bd_secsize / XFS_LOG_BASIC);
                struct replay_sector *sector = find_sector(s, home_sector - home_sector % step);

                sector->freed_inodes |= 1u << ((size_t)(home - sector->data) / r->inode_size);
                return 0;
        }
        if (fields & XFS_ILOG_DEV) {
                unsigned char device[4];

                store_be32(device, xfs_le32(p + 24));
                error = stage_bytes(s, block, offset + XFS_INODE_CORE, device, sizeof(device));
        } else {
                error = stage_fork(s, block, offset + XFS_INODE_CORE, &data);
        }
        if (error == 0)
                error = stage_fork(s, block, offset + XFS_INODE_CORE + split, &attr);
        return error;
}

static int
valid_intent_extent(const struct xfs_recovery *r, uint64_t fsb, uint32_t blocks)
{
        const unsigned sectors = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        const unsigned device_step = r->dev->bd_secsize / XFS_LOG_BASIC;
        const uint64_t limit = volume_basic_blocks(r);
        const uint64_t log = r->log_first * device_step;
        const uint64_t log_end = log + r->log_sectors * device_step;
        uint64_t ag = fsb >> r->ag_shift;
        uint64_t agb = fsb & ((UINT64_C(1) << r->ag_shift) - 1);
        uint64_t start, length = (uint64_t)blocks * sectors;

        if (ag >= r->ag_count || agb >= r->ag_blocks || blocks == 0 ||
            blocks > r->ag_blocks - agb ||
            agb * XFS_BLOCK_SIZE < 4u * r->log_sector_step * r->dev->bd_secsize)
                return 0;
        start = (ag * r->ag_blocks + agb) * sectors;
        return start < limit && length <= limit - start &&
            (start >= log_end || start + length <= log);
}

static int
match_intent(struct buffer_scan *s, const struct xfs_log_region *region, unsigned kind)
{
        struct xfs_log_extent_item decoded;
        struct active_intent **link, *intent;

        if (xfs_log_extent_decode(region->bytes, region->length, &decoded) != 0)
                return EIO;
        link = &s->intent[hash_block(decoded.id)];
        while (*link != NULL && (*link)->id != decoded.id)
                link = &(*link)->next;
        intent = *link;
        if (kind == XFS_LI_EFD) {
                /* An intent preceding the active tail may have a completion here. */
                if (intent != NULL) {
                        *link = intent->next;
                        kmem_free(intent, sizeof(*intent) + intent->extent_bytes);
                        s->pending--;
                }
                return 0;
        }

        if (intent != NULL)
                return EIO;
        const unsigned char *extent = decoded.extents;

        for (uint32_t i = 0; i < decoded.count; i++, extent += decoded.stride)
                if (!valid_intent_extent(s->r, xfs_le64(extent), xfs_le32(extent + 8)))
                        return EIO;
        size_t bytes = s->keep_extents ? (size_t)decoded.count * decoded.stride : 0;

        intent = kmem_alloc(sizeof(*intent) + bytes, KM_NOSLEEP);
        if (intent == NULL)
                return ENOMEM;
        intent->next = NULL;
        intent->id = decoded.id;
        intent->selected = 0;
        intent->extent_bytes = bytes;
        intent->count = decoded.count;
        intent->stride = decoded.stride;
        if (bytes != 0)
                memcpy(intent->extents, decoded.extents, bytes);
        *link = intent;
        s->pending++;
        return 0;
}

static int
stage_checkpoint(void *arg, uint32_t tid __unused, const struct xfs_log_region *first)
{
        struct buffer_scan *s = arg;
        int scan_items = s->collect_cancels || s->retire_cancel_plan != NULL;

        s->checkpoint++;
        /* Allocation buffers precede inode cores, and unlinked pointers go last. */
        for (unsigned pass = 0; pass < (scan_items ? 1u : 3u); pass++) {
                const struct xfs_log_region *r = first;

                while (r != NULL) {
                        unsigned kind, vectors, order;
                        int error;

                        if (r->length < 4)
                                return EIO;
                        kind = xfs_le16(r->bytes);
                        vectors = xfs_le16(r->bytes + 2);
                        if (kind == XFS_LI_EFI || kind == XFS_LI_EFD) {
                                if (s->collect_cancels) {
                                        error = match_intent(s, r, kind);
                                        if (error != 0)
                                                return error;
                                }
                                /* The first walk proved both are single-vector items. */
                                r = r->next;
                                continue;
                        }
                        if (kind == XFS_LI_INODE) {
                                order = 1;
                        } else if (kind == XFS_LI_BUF && r->length >= 20) {
                                order = (xfs_le16(r->bytes + 4) & XFS_BLF_INODE_BUF) ? 2 : 0;
                        } else {
                                return EOPNOTSUPP;
                        }
                        if (!scan_items && pass != order) {
                                while (vectors-- != 0)
                                        r = r->next;
                                continue;
                        }
                        error = kind == XFS_LI_INODE ? stage_inode(s, &r) :
                            stage_buffer(s, &r);
                        if (error != 0)
                                return error;
                }
        }
        return 0;
}

static void
store_be32(unsigned char *p, uint32_t value)
{
        p[0] = (unsigned char)(value >> 24);
        p[1] = (unsigned char)(value >> 16);
        p[2] = (unsigned char)(value >> 8);
        p[3] = (unsigned char)value;
}

static void
store_be64(unsigned char *p, uint64_t value)
{
        store_be32(p, (uint32_t)(value >> 32));
        store_be32(p + 4, (uint32_t)value);
}

/* Read from the replay view without retaining sectors that will not be written. */
static int
recovery_sector(const struct buffer_scan *s, uint64_t block, unsigned char *scratch,
    const unsigned char **out)
{
        const struct xfs_recovery *r = s->r;
        const unsigned device_step = r->dev->bd_secsize / XFS_LOG_BASIC;

        if (!valid_destination(r, block, r->log_sector_step * device_step))
                return EIO;
        const struct replay_sector *staged = find_sector(s, block);

        *out = staged != NULL ? staged->data : scratch;
        return staged != NULL ? 0 : blkdev_read(r->dev, block / device_step,
            scratch, r->log_sector_step);
}

static int
read_afterimage(const struct buffer_scan *s, uint64_t block, unsigned bytes,
    unsigned char *out)
{
        unsigned size = s->r->log_sector_step * s->r->dev->bd_secsize;

        if (!valid_destination(s->r, block, bytes / XFS_LOG_BASIC))
                return EIO;
        for (unsigned offset = 0; offset < bytes; offset += size) {
                const unsigned char *src;
                int error = recovery_sector(s, block + offset / XFS_LOG_BASIC,
                    out + offset, &src);

                if (error != 0)
                        return error;
                if (src != out + offset)
                        memcpy(out + offset, src, size);
        }
        return 0;
}

static size_t
orphan_image_payload(unsigned size, int cancelled)
{
        return XFS_BUF_FORMAT_BYTES(size) + XFS_LOG_OP_SIZE +
            (cancelled ? 0 : XFS_LOG_OP_SIZE + size);
}

static int
insert_orphan_image(const struct buffer_scan *s, struct xfs_replay_orphans *plan,
    struct orphan_afterimage **link, uint64_t block, unsigned size, unsigned type,
    unsigned char **out)
{
        int cancel = out == NULL;
        unsigned data_size = cancel ? 0 : size;
        size_t payload = orphan_image_payload(size, cancel);

        if (plan->payload + payload > s->r->record_size)
                return ENOSPC;
        struct orphan_afterimage *image = kmem_alloc(sizeof(*image) + data_size, KM_NOSLEEP);

        if (image == NULL)
                return ENOMEM;
        if (!cancel) {
                int error = read_afterimage(s, block, size, image->data);

                if (error != 0) {
                        kmem_free(image, sizeof(*image) + data_size);
                        return error;
                }
                *out = image->data;
        }
        image->block = block;
        image->size = size;
        image->type = type;
        image->cancelled = cancel;
        image->next = *link;
        *link = image;
        plan->payload += payload;
        plan->buffer_vectors += cancel ? 1 : 2;
        return 0;
}

/* A null output stages a cancellation for a buffer being freed. */
static int
stage_orphan_image(const struct buffer_scan *s, struct xfs_replay_orphans *plan,
    uint64_t block, unsigned size, unsigned type, unsigned char **out)
{
        struct orphan_afterimage **link = &plan->images;
        uint64_t end = block + size / XFS_LOG_BASIC;

        while (*link != NULL && (*link)->block < block) {
                if ((*link)->block + (*link)->size / XFS_LOG_BASIC > block)
                        return EIO;
                link = &(*link)->next;
        }
        if (*link != NULL && (*link)->block < end) {
                if (out == NULL || (*link)->cancelled || (*link)->block != block ||
                    (*link)->size != size || (*link)->type != type)
                        return EIO;
                *out = (*link)->data;
                return 0;
        }
        return insert_orphan_image(s, plan, link, block, size, type, out);
}

static void *grow_alloc_array(void *, size_t *, size_t, size_t);

struct orphan_bmap {
        const struct buffer_scan *scan;
        struct xfs_replay_orphans *plan;
        unsigned char *scratch;
        uint64_t left[BMAP_MAX_LEVEL], right[BMAP_MAX_LEVEL];
        uint64_t end, blocks;
        uint32_t remaining;
        int attribute;
        /* With keep_records set, leaf records are kept for a directory check. */
        int keep_records;
        unsigned char *records;
        size_t record_count, record_capacity;
};

static int
reserve_orphan_extents(struct orphan_bmap *map, unsigned count)
{
        struct xfs_replay_orphans *plan = map->plan;
        size_t total = plan->extent_count + count;

        if (16 + total * 16 + XFS_LOG_OP_SIZE > map->scan->r->record_size)
                return ENOSPC;
        struct xfs_log_free_extent *extents = grow_alloc_array(plan->extents,
            &plan->extent_capacity, total, sizeof(*extents));

        if (extents == NULL)
                return ENOMEM;
        plan->extents = extents;
        return 0;
}

static int
collect_orphan_extents(struct orphan_bmap *map, const unsigned char *p, unsigned count)
{
        const struct xfs_recovery *r = map->scan->r;
        struct xfs_replay_orphans *plan = map->plan;

        if (count > map->remaining)
                return EIO;
        if (count == 0)
                return 0;
        int error = reserve_orphan_extents(map, count);

        if (error != 0)
                return error;
        if (map->keep_records) {
                unsigned char *records = grow_alloc_array(map->records, &map->record_capacity,
                    map->record_count + count, 16);

                if (records == NULL)
                        return ENOMEM;
                map->records = records;
                memcpy(records + map->record_count * 16, p, (size_t)count * 16);
                map->record_count += count;
        }
        for (unsigned i = 0; i < count; i++, p += 16) {
                struct xfs_extent extent;

                xfs_decode_extent(p, &extent);
                if (extent.start < map->end || (map->attribute && extent.unwritten) ||
                    !valid_intent_extent(r, extent.disk, extent.count))
                        return EIO;
                map->end = extent.start + extent.count;
                map->blocks += extent.count;
                plan->extents[plan->extent_count++] = (struct xfs_log_free_extent){
                        extent.disk, extent.count
                };
        }
        map->remaining -= count;
        return 0;
}

static uint64_t
orphan_basic_block(const struct xfs_recovery *r, uint64_t fsb)
{
        uint64_t ag = fsb >> r->ag_shift;
        uint64_t agb = fsb & ((UINT64_C(1) << r->ag_shift) - 1);

        return (ag * r->ag_blocks + agb) * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
}

static int
cancel_retired_buffer(struct buffer_scan *s, uint64_t block, unsigned sectors)
{
        struct xfs_replay_orphans *plan = s->retire_cancel_plan;
        uint64_t end = block + sectors;

        for (size_t i = 0; i < plan->retired_count; i++) {
                uint64_t start = orphan_basic_block(s->r, plan->retired[i].fsb);
                uint64_t limit = start + plan->retired[i].blocks * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);

                if (block >= limit || end <= start)
                        continue;
                if (block < start || end > limit)
                        return EOPNOTSUPP;
                unsigned bytes = sectors * XFS_LOG_BASIC;

                for (const struct orphan_afterimage *image = plan->images; image != NULL; image = image->next)
                        if (image->cancelled && image->block == block && image->size == bytes)
                                return 0;
                /* All after-images are staged. Older ranges may overlap and need exact cancellations. */
                return insert_orphan_image(s, plan, &plan->images, block, bytes, 0, NULL);
        }
        return 0;
}

static int
collect_orphan_bmap(struct orphan_bmap *map, uint64_t fsb, unsigned level, uint64_t key)
{
        const struct xfs_recovery *r = map->scan->r;
        const unsigned max = (XFS_BLOCK_SIZE - BMAP_LONG_HEADER) / 16;
        unsigned char *p = map->scratch + level * XFS_BLOCK_SIZE;

        if (map->remaining == 0 || key >= (UINT64_C(1) << 54) || key < map->end ||
            !valid_intent_extent(r, fsb, 1))
                return EIO;
        uint64_t block = orphan_basic_block(r, fsb);
        int error = read_afterimage(map->scan, block, XFS_BLOCK_SIZE, p);

        if (error != 0)
                return error;
        unsigned count = xfs_be16(p + 6);
        const unsigned char *keys = p + BMAP_LONG_HEADER;
        uint64_t first = xfs_be64(keys);

        if (level == 0)
                first = (first >> 9) & ((UINT64_C(1) << 54) - 1);
        if (xfs_be32(p) != BMAP_MAGIC || xfs_be16(p + 4) != level || count == 0 ||
            count > max || first != key || xfs_be64(p + 8) != map->left[level] ||
            (map->left[level] != UINT64_MAX && map->right[level] != fsb))
                return EIO;
        map->left[level] = fsb;
        map->right[level] = xfs_be64(p + 16);
        error = reserve_orphan_extents(map, 1);
        if (error == 0)
                error = stage_orphan_image(map->scan, map->plan, block, XFS_BLOCK_SIZE,
                    XFS_BLFT_BTREE, NULL);
        if (error != 0)
                return error;
        map->plan->extents[map->plan->extent_count++] = (struct xfs_log_free_extent){ fsb, 1 };
        map->blocks++;
        if (level == 0)
                return collect_orphan_extents(map, keys, count);
        const unsigned char *ptrs = keys + max * 8;

        for (unsigned i = 0; i < count; i++) {
                error = collect_orphan_bmap(map, xfs_be64(ptrs + i * 8),
                    level - 1, xfs_be64(keys + i * 8));
                if (error != 0)
                        return error;
        }
        return 0;
}

static int
collect_orphan_map(struct orphan_bmap *map, const unsigned char *fork, unsigned bytes,
    unsigned format, uint32_t extents)
{
        int error;

        map->remaining = extents;
        map->end = 0;
        if (format == XFS_EXTENTS) {
                if (extents > bytes / 16)
                        return EIO;
                error = collect_orphan_extents(map, fork, extents);
        } else {
                if (format != XFS_BTREE)
                        return EOPNOTSUPP;
                if (bytes < BMAP_ROOT_HEADER)
                        return EIO;
                unsigned depth = xfs_be16(fork), count = xfs_be16(fork + 2);
                unsigned max = (bytes - BMAP_ROOT_HEADER) / 16;
                const unsigned char *keys = fork + BMAP_ROOT_HEADER;
                const unsigned char *ptrs = keys + max * 8;

                if (depth == 0 || depth > BMAP_MAX_LEVEL || count == 0 || count > max)
                        return EIO;
                map->scratch = kmem_alloc(depth * XFS_BLOCK_SIZE, KM_NOSLEEP);
                if (map->scratch == NULL)
                        return ENOMEM;
                for (unsigned i = 0; i < depth; i++)
                        map->left[i] = map->right[i] = UINT64_MAX;
                error = 0;
                for (unsigned i = 0; i < count && error == 0; i++)
                        error = collect_orphan_bmap(map, xfs_be64(ptrs + i * 8),
                            depth - 1, xfs_be64(keys + i * 8));
                for (unsigned i = 0; i < depth && error == 0; i++)
                        if (map->right[i] != UINT64_MAX)
                                error = EIO;
                kmem_free(map->scratch, depth * XFS_BLOCK_SIZE);
                map->scratch = NULL;
        }
        return error == 0 && map->remaining != 0 ? EIO : error;
}

static int
collect_orphan_symlink(struct orphan_bmap *map, const unsigned char *inode, unsigned bytes)
{
        const unsigned char *fork = inode + XFS_INODE_CORE;
        uint64_t size = xfs_be64(inode + 56);
        uint32_t extents = xfs_be32(inode + 76);
        struct xfs_extent extent;

        if (size == 0 || size > XFS_SYMLINK_MAX)
                return EIO;
        if (inode[5] == XFS_LOCAL)
                return extents == 0 && size <= bytes && xfs_valid_symlink_target(fork, size) ? 0 : EIO;
        if (inode[5] != XFS_EXTENTS || extents != 1 || bytes < 16)
                return EIO;
        xfs_decode_extent(fork, &extent);
        if (extent.start != 0 || extent.count != 1 || extent.unwritten)
                return EIO;
        int error = collect_orphan_map(map, fork, bytes, XFS_EXTENTS, extents);

        if (error != 0)
                return error;
        unsigned char *target = kmem_alloc(XFS_BLOCK_SIZE, KM_NOSLEEP);

        if (target == NULL)
                return ENOMEM;
        uint64_t block = orphan_basic_block(map->scan->r, extent.disk);

        error = read_afterimage(map->scan, block, XFS_BLOCK_SIZE, target);
        if (error == 0 && !xfs_valid_symlink_target(target, size))
                error = EIO;
        kmem_free(target, XFS_BLOCK_SIZE);
        if (error != 0)
                return error;
        return stage_orphan_image(map->scan, map->plan, block, XFS_BLOCK_SIZE, 0, NULL);
}

static int
collect_orphan_block_dir(struct orphan_bmap *map, const unsigned char *fork,
    unsigned capacity, unsigned extents, uint64_t ino, uint64_t *parent)
{
        const struct xfs_recovery *r = map->scan->r;
        unsigned blocks = 1u << r->dir_shift;
        unsigned size = blocks * XFS_BLOCK_SIZE;
        unsigned logical = 0;
        size_t first = map->plan->extent_count;

        if (extents == 0 || extents > blocks || extents > capacity / 16)
                return EIO;
        for (unsigned i = 0; i < extents; i++) {
                struct xfs_extent extent;

                xfs_decode_extent(fork + i * 16, &extent);
                if (extent.start != logical || extent.count > blocks - logical || extent.unwritten)
                        return EIO;
                logical += extent.count;
        }
        if (logical != blocks)
                return EIO;
        int error = collect_orphan_map(map, fork, capacity, XFS_EXTENTS, extents);

        if (error != 0)
                return error;
        unsigned char *data = kmem_alloc(size, KM_NOSLEEP);

        if (data == NULL)
                return ENOMEM;
        unsigned offset = 0;

        /* Compound directory buffers have one journal format per mapped segment. */
        for (unsigned i = 0; i < extents && error == 0; i++) {
                const struct xfs_log_free_extent *extent = &map->plan->extents[first + i];
                uint64_t block = orphan_basic_block(r, extent->fsb);
                unsigned length = extent->blocks * XFS_BLOCK_SIZE;

                error = read_afterimage(map->scan, block, length, data + offset);
                if (error == 0)
                        error = stage_orphan_image(map->scan, map->plan, block, length, 0, NULL);
                offset += length;
        }
        if (error == 0)
                error = xfs_empty_block_dir(data, size, r->ftype, ino, parent);
        kmem_free(data, size);
        return error;
}

/* A directory with blocks in the leaf space is in leaf or node format. */
static int
orphan_leaf_dir(const unsigned char *fork, unsigned capacity, unsigned extents)
{
        struct xfs_extent last;

        if (extents == 0 || extents > capacity / 16)
                return 0;
        xfs_decode_extent(fork + (extents - 1) * 16, &last);
        return last.start >= XFS_DIR_SPACE / XFS_BLOCK_SIZE;
}

/*
 * The extent records, already collected for freeing, come from the inode
 * or from the leaves of its B+tree mapping. Each directory block must lie
 * within one extent, so that it can be read whole and its buffer
 * cancelled whole. Logged writes to a block are cancelled with the same
 * range that the directory buffer used.
 */
static int
collect_orphan_leaf_dir(struct orphan_bmap *map, const unsigned char *fork,
    size_t extents, uint64_t size, uint64_t ino, uint64_t *parent)
{
        const struct xfs_recovery *r = map->scan->r;
        const unsigned blocks = 1u << r->dir_shift;
        const unsigned dir_size = XFS_BLOCK_SIZE << r->dir_shift;
        struct xfs_empty_dir dir = { .self = ino };

        for (size_t i = 0; i < extents; i++) {
                struct xfs_extent extent;

                xfs_decode_extent(fork + i * 16, &extent);
                if (extent.unwritten || extent.start % blocks != 0 || extent.count % blocks != 0)
                        return EIO;
        }
        int error = 0;
        unsigned char *data = kmem_alloc(dir_size, KM_NOSLEEP);

        if (data == NULL)
                return ENOMEM;
        for (size_t i = 0; i < extents && error == 0; i++) {
                struct xfs_extent extent;

                xfs_decode_extent(fork + i * 16, &extent);
                for (uint64_t done = 0; done < extent.count && error == 0; done += blocks) {
                        uint64_t block = orphan_basic_block(r, extent.disk + done);

                        error = read_afterimage(map->scan, block, dir_size, data);
                        if (error == 0)
                                error = xfs_empty_dir_block(data, dir_size,
                                    (extent.start + done) * XFS_BLOCK_SIZE, r->ftype, &dir);
                        if (error == 0)
                                error = stage_orphan_image(map->scan, map->plan, block,
                                    dir_size, 0, NULL);
                }
        }
        kmem_free(data, dir_size);
        if (error == 0)
                error = xfs_empty_dir_done(&dir);
        if (error == 0 && size != 0 && size != dir.data_end)
                error = EIO;
        if (error == 0)
                *parent = dir.parent;
        return error;
}

static int
collect_orphan_directory(struct orphan_bmap *map, const unsigned char *inode, unsigned bytes,
    uint64_t ino)
{
        const struct xfs_recovery *r = map->scan->r;
        const unsigned char *fork = inode + XFS_INODE_CORE;
        uint64_t size = xfs_be64(inode + 56), parent;
        uint32_t extents = xfs_be32(inode + 76);
        int error;

        if (inode[5] == XFS_LOCAL) {
                if (extents != 0 || size > bytes)
                        return EIO;
                error = xfs_empty_short_dir(fork, size, &parent);
        } else {
                unsigned dir_size = XFS_BLOCK_SIZE << r->dir_shift;

                /* Only a leaf or node directory needs a B+tree mapping. */
                if (inode[5] == XFS_BTREE) {
                        map->keep_records = 1;
                        error = collect_orphan_map(map, fork, bytes, XFS_BTREE, extents);
                        if (error == 0 && !orphan_leaf_dir(map->records,
                            (unsigned)map->record_count * 16, (unsigned)map->record_count))
                                error = EIO;
                        if (error == 0)
                                error = collect_orphan_leaf_dir(map, map->records,
                                    map->record_count, size, ino, &parent);
                        kmem_free(map->records, map->record_capacity * 16);
                        map->records = NULL;
                        map->record_count = map->record_capacity = 0;
                        map->keep_records = 0;
                        goto checked;
                }
                if (inode[5] != XFS_EXTENTS)
                        return EOPNOTSUPP;
                /* Inactivation can commit the zero size before its block frees. */
                if (size == 0 && extents == 0)
                        return 0;
                if (orphan_leaf_dir(fork, bytes, extents)) {
                        error = collect_orphan_map(map, fork, bytes, XFS_EXTENTS, extents);
                        if (error == 0)
                                error = collect_orphan_leaf_dir(map, fork, extents, size, ino,
                                    &parent);
                } else if (size != 0 && size != dir_size)
                        return EIO;
                else
                        error = collect_orphan_block_dir(map, fork, bytes, extents, ino, &parent);
        }
checked:
        if (error == 0 && (parent == ino || !valid_intent_extent(r, parent >> r->inop_shift, 1)))
                return EIO;
        return error;
}

static int
check_orphan_short_attrs(const unsigned char *fork, unsigned bytes)
{
        unsigned offset = 4;

        if (bytes < offset)
                return EIO;
        unsigned size = xfs_be16(fork);

        if (size < offset || size > bytes)
                return EIO;
        for (unsigned i = 0; i < fork[2]; i++) {
                const unsigned char *entry = fork + offset;

                if (size - offset < 3 || entry[0] == 0 ||
                    (unsigned)entry[0] + entry[1] > size - offset - 3)
                        return EIO;
                for (unsigned j = 0; j < entry[0]; j++)
                        if (entry[3 + j] == 0)
                                return EIO;
                offset += 3u + entry[0] + entry[1];
        }
        return offset == size ? 0 : EIO;
}

static int
collect_orphan_forks(const struct buffer_scan *s, struct xfs_replay_orphans *plan,
    const unsigned char *inode, unsigned mode, uint64_t ino)
{
        const unsigned char *fork = inode + XFS_INODE_CORE;
        const unsigned bytes = s->r->inode_size - XFS_INODE_CORE;
        const unsigned split = inode[82] * 8u;
        const unsigned data_bytes = split == 0 ? bytes : split;
        const unsigned attr_extents = xfs_be16(inode + 80);
        struct orphan_bmap map = { .scan = s, .plan = plan };
        int error;

        if (split >= bytes || ((split == 0 || inode[83] == XFS_LOCAL) && attr_extents != 0))
                return EIO;
        if (mode == S_IFLNK)
                error = collect_orphan_symlink(&map, inode, data_bytes);
        else if (mode == S_IFDIR)
                error = collect_orphan_directory(&map, inode, data_bytes, ino);
        else if (special_inode_mode(mode))
                error = valid_special_fork(inode[5], inode[82], xfs_be64(inode + 56),
                    xfs_be32(inode + 76)) ? 0 : EIO;
        else
                error = collect_orphan_map(&map, fork, data_bytes, inode[5], xfs_be32(inode + 76));

        if (error == 0 && split != 0) {
                if (inode[83] == XFS_LOCAL) {
                        error = check_orphan_short_attrs(fork + split, bytes - split);
                } else {
                        map.attribute = 1;
                        error = collect_orphan_map(&map, fork + split, bytes - split,
                            inode[83], attr_extents);
                }
        }
        if (error == 0 && map.blocks != xfs_be64(inode + 64))
                error = EIO;
        return error;
}

static void
discard_orphan_image(struct xfs_replay_orphans *plan, struct orphan_afterimage **link)
{
        struct orphan_afterimage *image = *link;

        *link = image->next;
        plan->payload -= orphan_image_payload(image->size, 0);
        plan->buffer_vectors -= 2;
        kmem_free(image, sizeof(*image) + image->size);
}

static int
discard_retired_inode_images(struct xfs_replay_orphans *plan, uint64_t start, unsigned sectors)
{
        struct orphan_afterimage **link = &plan->images;
        uint64_t end = start + sectors;

        /* Only inode cores from earlier reclaims in this checkpoint become obsolete. */
        while (*link != NULL && (*link)->block < end) {
                struct orphan_afterimage *image = *link;
                uint64_t limit = image->block + image->size / XFS_LOG_BASIC;

                if (limit <= start) {
                        link = &image->next;
                        continue;
                }
                if (image->cancelled || image->type != XFS_BLFT_DINO ||
                    image->size != XFS_BLOCK_SIZE || image->block < start || limit > end)
                        return EOPNOTSUPP;
                discard_orphan_image(plan, link);
        }
        return 0;
}

static int
count_orphan_inode_leaf(const struct xfs_recovery *r, uint64_t ag_fsb,
    const unsigned char *leaf, uint64_t *prev_end, uint64_t *inodes, uint64_t *free)
{
        unsigned count = xfs_be16(leaf + 6), blocks = 64u >> r->inop_shift;

        if (xfs_be32(leaf) != XFS_IBT_MAGIC || xfs_be16(leaf + 4) != 0 ||
            count == 0 || count > INOBT_LEAF_MAX)
                return EIO;
        for (unsigned i = 0; i < count; i++) {
                const unsigned char *entry = leaf + INOBT_HEADER + i * INOBT_RECORD;
                uint32_t start = xfs_be32(entry), agb = start >> r->inop_shift;
                uint64_t bitmap = xfs_be64(entry + 8);
                unsigned avail = 0;

                if (start < *prev_end || start % (1u << r->inop_shift) != 0 ||
                    agb >= r->ag_blocks || !valid_intent_extent(r, ag_fsb | agb, blocks))
                        return EIO;
                for (; bitmap != 0; bitmap &= bitmap - 1)
                        avail++;
                if (avail != xfs_be32(entry + 4))
                        return EIO;
                *free += avail;
                *prev_end = (uint64_t)start + 64;
        }
        *inodes += count * 64;
        return 0;
}

static const unsigned char *
find_orphan_tree_image(const struct xfs_replay_orphans *plan, uint64_t block)
{
        for (const struct orphan_afterimage *image = plan->images;
            image != NULL && image->block <= block; image = image->next) {
                if (image->block == block && image->size == XFS_BLOCK_SIZE &&
                    image->type == XFS_BLFT_BTREE && !image->cancelled)
                        return image->data;
        }
        return NULL;
}

struct orphan_inode_path {
        uint64_t block[INOBT_MAX_DEPTH];
        unsigned key_offset[INOBT_MAX_DEPTH];
        int found;
};

enum { INOBT_TARGET, INOBT_RIGHT, INOBT_LEFT, INOBT_PATHS };

struct orphan_inode_scan {
        const struct buffer_scan *scan;
        const struct xfs_replay_orphans *plan;
        struct orphan_inode_path *paths;
        struct orphan_inode_path cursor;
        unsigned char *leaf_scratch, *node_scratch;
        uint64_t ag_start, ag_fsb;
        uint64_t prev_end, inodes, free;
        uint32_t ag_length, chunk, chunk_blocks;
        uint32_t left[INOBT_MAX_DEPTH], right[INOBT_MAX_DEPTH];
};

static int
scan_orphan_inode_node(struct orphan_inode_scan *walk, uint32_t agb, unsigned level,
    int root, uint32_t key)
{
        const struct xfs_recovery *r = walk->scan->r;
        const unsigned fs_step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        uint64_t block = walk->ag_start + (uint64_t)agb * fs_step;

        if (agb >= walk->ag_length || !valid_intent_extent(r, walk->ag_fsb | agb, 1) ||
            (agb >= walk->chunk && agb - walk->chunk < walk->chunk_blocks))
                return EIO;
        const unsigned char *node = find_orphan_tree_image(walk->plan, block);

        if (node == NULL) {
                unsigned char *scratch = level == 0 ? walk->leaf_scratch :
                    walk->node_scratch + (level - 1) * XFS_BLOCK_SIZE;
                int error = read_afterimage(walk->scan, block, XFS_BLOCK_SIZE, scratch);

                if (error != 0)
                        return error;
                node = scratch;
        }
        unsigned count = xfs_be16(node + 6);
        unsigned max = level == 0 ? INOBT_LEAF_MAX : INOBT_NODE_MAX;
        unsigned min = root ? (level == 0 ? 1 : 2) : max / 2;
        const unsigned char *keys = node + INOBT_HEADER;

        if (xfs_be32(node) != XFS_IBT_MAGIC || xfs_be16(node + 4) != level ||
            count < min || count > max || xfs_be32(node + 8) != walk->left[level] ||
            (walk->left[level] != NULL_AGINO && walk->right[level] != agb) ||
            (!root && xfs_be32(keys) != key))
                return EIO;
        walk->left[level] = agb;
        walk->right[level] = xfs_be32(node + 12);
        if (level == 0) {
                walk->cursor.block[0] = block;
                for (unsigned i = 0; i < INOBT_PATHS; i++) {
                        if (walk->paths[i].block[0] != block)
                                continue;
                        walk->paths[i] = walk->cursor;
                        walk->paths[i].found = 1;
                }
                return count_orphan_inode_leaf(r, walk->ag_fsb, node,
                    &walk->prev_end, &walk->inodes, &walk->free);
        }
        const unsigned char *ptrs = keys + INOBT_NODE_MAX * 4;
        walk->cursor.block[level] = block;

        for (unsigned i = 0; i < count; i++) {
                walk->cursor.key_offset[level] = INOBT_HEADER + i * 4;
                int error = scan_orphan_inode_node(walk, xfs_be32(ptrs + i * 4),
                    level - 1, 0, xfs_be32(keys + i * 4));

                if (error != 0)
                        return error;
        }
        return 0;
}

static int
check_orphan_inode_tree(const struct buffer_scan *s, const struct xfs_replay_orphans *plan,
    const unsigned char *agi, uint64_t ag_start, uint32_t chunk,
    unsigned char *scratch, struct orphan_inode_path paths[INOBT_PATHS])
{
        const struct xfs_recovery *r = s->r;
        const unsigned fs_step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        unsigned depth = xfs_be32(agi + 24);

        if (depth == 0 || depth > INOBT_MAX_DEPTH)
                return EIO;
        size_t bytes = (depth - 1) * XFS_BLOCK_SIZE;
        struct orphan_inode_scan walk = {
                .scan = s, .plan = plan, .paths = paths, .leaf_scratch = scratch,
                .ag_start = ag_start, .chunk = chunk,
                .ag_fsb = (ag_start / ((uint64_t)r->ag_blocks * fs_step)) << r->ag_shift,
                .ag_length = xfs_be32(agi + 12), .chunk_blocks = 64u >> r->inop_shift
        };

        if (bytes != 0) {
                walk.node_scratch = kmem_alloc(bytes, KM_NOSLEEP);
                if (walk.node_scratch == NULL)
                        return ENOMEM;
        }
        memset(walk.left, 0xff, sizeof(walk.left));
        memset(walk.right, 0xff, sizeof(walk.right));
        int error = scan_orphan_inode_node(&walk, xfs_be32(agi + 20), depth - 1, 1, 0);

        if (walk.node_scratch != NULL)
                kmem_free(walk.node_scratch, bytes);
        if (error != 0)
                return error;
        for (unsigned i = 0; i < depth; i++)
                if (walk.right[i] != NULL_AGINO)
                        return EIO;
        for (unsigned i = 0; i < INOBT_PATHS; i++)
                if (paths[i].block[0] != UINT64_MAX && !paths[i].found)
                        return EIO;
        return walk.inodes == xfs_be32(agi + 16) &&
            walk.free == xfs_be32(agi + 28) ? 0 : EIO;
}

static int
update_orphan_inode_keys(const struct buffer_scan *s, struct xfs_replay_orphans *plan,
    const struct orphan_inode_path *path, unsigned level, unsigned depth, uint32_t key)
{
        for (; level < depth; level++) {
                unsigned char *parent;
                int error = stage_orphan_image(s, plan, path->block[level], XFS_BLOCK_SIZE,
                    XFS_BLFT_BTREE, &parent);

                if (error != 0)
                        return error;
                store_be32(parent + path->key_offset[level], key);
                if (path->key_offset[level] != INOBT_HEADER)
                        break;
        }
        return 0;
}

static int
borrow_orphan_inode_record(const struct buffer_scan *s, struct xfs_replay_orphans *plan,
    unsigned char *tree, const struct orphan_inode_path paths[INOBT_PATHS], unsigned depth,
    unsigned char *scratch)
{
        unsigned count = xfs_be16(tree + 6);
        unsigned char *records = tree + INOBT_HEADER;

        /* The root and sibling links have already been checked in the staged tree. */
        for (unsigned side = INOBT_RIGHT; side <= INOBT_LEFT; side++) {
                uint64_t block = paths[side].block[0];

                if (block == UINT64_MAX)
                        continue;
                const unsigned char *view = find_orphan_tree_image(plan, block);
                int error;

                if (view == NULL) {
                        error = read_afterimage(s, block, XFS_BLOCK_SIZE, scratch);
                        if (error != 0)
                                return error;
                        view = scratch;
                }
                unsigned available = xfs_be16(view + 6);

                if (available <= INOBT_LEAF_MAX / 2)
                        continue;
                unsigned char *sibling;

                error = stage_orphan_image(s, plan, block, XFS_BLOCK_SIZE, XFS_BLFT_BTREE, &sibling);
                if (error != 0)
                        return error;
                unsigned char *source = sibling + INOBT_HEADER;
                unsigned char *last = source + (available - 1) * INOBT_RECORD;

                if (side == INOBT_RIGHT) {
                        memcpy(records + count * INOBT_RECORD, source, INOBT_RECORD);
                        memmove(source, source + INOBT_RECORD, (size_t)(last - source));
                        error = update_orphan_inode_keys(s, plan, &paths[side], 1, depth, xfs_be32(source));
                        if (error != 0)
                                return error;
                } else {
                        memmove(records + INOBT_RECORD, records, count * INOBT_RECORD);
                        memcpy(records, last, INOBT_RECORD);
                }
                memset(last, 0, INOBT_RECORD);
                store_be32(sibling + 4, available - 1);
                store_be32(tree + 4, count + 1);
                plan->moved_inode_records = 1;
                return 0;
        }
        return ENOENT;
}

static int
queue_orphan_retirement(const struct buffer_scan *s, struct xfs_replay_orphans *plan,
    uint64_t fsb, unsigned blocks)
{
        struct xfs_log_free_extent *retired = grow_alloc_array(plan->retired,
            &plan->retired_capacity, plan->retired_count + 1, sizeof(*retired));

        if (retired == NULL)
                return ENOMEM;
        plan->retired = retired;
        struct orphan_bmap map = { .scan = s, .plan = plan };
        int error = reserve_orphan_extents(&map, 1);

        if (error != 0)
                return error;
        struct xfs_log_free_extent extent = { fsb, blocks };

        plan->retired[plan->retired_count++] = extent;
        plan->extents[plan->extent_count++] = extent;
        return 0;
}

static int
retire_orphan_inode_tree_block(const struct buffer_scan *s, struct xfs_replay_orphans *plan,
    uint64_t ag_start, uint32_t agb)
{
        const unsigned fs_step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        const struct xfs_recovery *r = s->r;
        uint64_t block = ag_start + (uint64_t)agb * fs_step;
        struct orphan_afterimage **link = &plan->images;

        while (*link != NULL && (*link)->block < block)
                link = &(*link)->next;
        if (*link == NULL || (*link)->block != block || (*link)->size != XFS_BLOCK_SIZE ||
            (*link)->type != XFS_BLFT_BTREE || (*link)->cancelled)
                return EIO;
        discard_orphan_image(plan, link);
        return queue_orphan_retirement(s, plan,
            (ag_start / ((uint64_t)r->ag_blocks * fs_step) << r->ag_shift) | agb, 1);
}

static void
set_inode_node_count(unsigned char *node, unsigned level, unsigned count)
{
        store_be32(node + 4, (uint32_t)level << 16 | count);
}

/* A tree block as recovery has staged it, or else as it is at home. */
static int
view_orphan_tree_block(const struct buffer_scan *s, const struct xfs_replay_orphans *plan,
    uint64_t block, unsigned char *scratch, const unsigned char **out)
{
        const unsigned char *view = find_orphan_tree_image(plan, block);

        if (view == NULL) {
                int error = read_afterimage(s, block, XFS_BLOCK_SIZE, scratch);

                if (error != 0)
                        return error;
                view = scratch;
        }
        *out = view;
        return 0;
}

/*
 * Find the ancestors of the internal node at the given level whose first
 * key is key. The whole tree was validated before the first change, and
 * every change keeps the parent keys equal to their children's first
 * keys, so a descent by key reaches the node.
 */
static int
find_orphan_inode_path(const struct buffer_scan *s, const struct xfs_replay_orphans *plan,
    uint64_t ag_start, const unsigned char *agi, unsigned level, uint64_t block,
    uint32_t key, unsigned char *scratch, struct orphan_inode_path *path)
{
        const unsigned fs_step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        unsigned depth = xfs_be32(agi + 24);
        uint32_t child = xfs_be32(agi + 20), length = xfs_be32(agi + 12);

        if (level + 1 >= depth || depth > INOBT_MAX_DEPTH)
                return EIO;
        for (unsigned l = depth - 1; l > level; l--) {
                uint64_t node_block = ag_start + (uint64_t)child * fs_step;
                const unsigned char *node;
                int error;

                if (child >= length)
                        return EIO;
                error = view_orphan_tree_block(s, plan, node_block, scratch, &node);
                if (error != 0)
                        return error;
                const unsigned char *keys = node + INOBT_HEADER;
                unsigned count = xfs_be16(node + 6), i = 0;

                if (xfs_be32(node) != XFS_IBT_MAGIC || xfs_be16(node + 4) != l ||
                    count == 0 || count > INOBT_NODE_MAX || xfs_be32(keys) > key)
                        return EIO;
                while (i + 1 < count && xfs_be32(keys + (i + 1) * 4) <= key)
                        i++;
                path->block[l] = node_block;
                path->key_offset[l] = INOBT_HEADER + i * 4;
                child = xfs_be32(keys + INOBT_NODE_MAX * 4 + i * 4);
                if (l == level + 1 && (xfs_be32(keys + i * 4) != key ||
                    ag_start + (uint64_t)child * fs_step != block))
                        return EIO;
        }
        path->block[level] = block;
        return 0;
}

static int remove_orphan_inode_child(const struct buffer_scan *, struct xfs_replay_orphans *,
    uint64_t, unsigned char *, const struct orphan_inode_path *, unsigned, unsigned char *);

/*
 * Give an internal node below its minimum one entry from a sibling that
 * has more than the minimum, right sibling first. ENOENT means neither
 * sibling can spare one.
 */
static int
borrow_orphan_inode_child(const struct buffer_scan *s, struct xfs_replay_orphans *plan,
    uint64_t ag_start, const unsigned char *agi, const struct orphan_inode_path *path,
    unsigned level, unsigned char *node, unsigned char *scratch)
{
        const unsigned fs_step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        unsigned depth = xfs_be32(agi + 24), count = xfs_be16(node + 6);
        unsigned char *keys = node + INOBT_HEADER, *ptrs = keys + INOBT_NODE_MAX * 4;
        const uint32_t links[2] = { xfs_be32(node + 12), xfs_be32(node + 8) };

        for (unsigned side = 0; side < 2; side++) {
                uint64_t block = ag_start + (uint64_t)links[side] * fs_step;
                struct orphan_inode_path sibling_path;
                const unsigned char *view;
                unsigned char *sibling;
                int error;

                if (links[side] == NULL_AGINO)
                        continue;
                error = view_orphan_tree_block(s, plan, block, scratch, &view);
                if (error != 0)
                        return error;
                unsigned available = xfs_be16(view + 6);

                if (xfs_be32(view) != XFS_IBT_MAGIC || xfs_be16(view + 4) != level ||
                    available > INOBT_NODE_MAX)
                        return EIO;
                if (available <= INOBT_NODE_MIN)
                        continue;
                /* A right sibling's first key changes, so its ancestors do too. */
                if (side == 0) {
                        error = find_orphan_inode_path(s, plan, ag_start, agi, level, block,
                            xfs_be32(view + INOBT_HEADER), scratch, &sibling_path);
                        if (error != 0)
                                return error;
                }
                error = stage_orphan_image(s, plan, block, XFS_BLOCK_SIZE, XFS_BLFT_BTREE, &sibling);
                if (error != 0)
                        return error;
                unsigned char *source_keys = sibling + INOBT_HEADER;
                unsigned char *source_ptrs = source_keys + INOBT_NODE_MAX * 4;
                unsigned last = available - 1;

                if (side == 0) {
                        store_be32(keys + count * 4, xfs_be32(source_keys));
                        store_be32(ptrs + count * 4, xfs_be32(source_ptrs));
                        memmove(source_keys, source_keys + 4, last * 4);
                        memmove(source_ptrs, source_ptrs + 4, last * 4);
                } else {
                        memmove(keys + 4, keys, count * 4);
                        memmove(ptrs + 4, ptrs, count * 4);
                        store_be32(keys, xfs_be32(source_keys + last * 4));
                        store_be32(ptrs, xfs_be32(source_ptrs + last * 4));
                }
                store_be32(source_keys + last * 4, 0);
                store_be32(source_ptrs + last * 4, 0);
                set_inode_node_count(sibling, level, last);
                set_inode_node_count(node, level, count + 1);
                if (side == 0)
                        return update_orphan_inode_keys(s, plan, &sibling_path, level + 1, depth,
                            xfs_be32(source_keys));
                return update_orphan_inode_keys(s, plan, path, level + 1, depth, xfs_be32(keys));
        }
        return ENOENT;
}

/*
 * Merge an internal node below its minimum with a sibling at the minimum:
 * the right sibling into the node, or else the node into its left
 * sibling. The emptied block leaves its parent, which may in turn fall
 * below its own minimum, and is retired.
 */
static int
merge_orphan_inode_nodes(const struct buffer_scan *s, struct xfs_replay_orphans *plan,
    uint64_t ag_start, unsigned char *agi, const struct orphan_inode_path *path,
    unsigned level, unsigned char *node, unsigned char *scratch)
{
        const unsigned fs_step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        uint32_t right = xfs_be32(node + 12), left = xfs_be32(node + 8);
        uint64_t node_block = path->block[level], from_block;
        struct orphan_inode_path gone_path;
        unsigned char *into, *from;
        int error;

        if (right != NULL_AGINO) {
                const unsigned char *view;

                from_block = ag_start + (uint64_t)right * fs_step;
                into = node;
                error = view_orphan_tree_block(s, plan, from_block, scratch, &view);
                if (error == 0)
                        error = find_orphan_inode_path(s, plan, ag_start, agi, level, from_block,
                            xfs_be32(view + INOBT_HEADER), scratch, &gone_path);
        } else if (left != NULL_AGINO) {
                from_block = node_block;
                gone_path = *path;
                error = stage_orphan_image(s, plan, ag_start + (uint64_t)left * fs_step,
                    XFS_BLOCK_SIZE, XFS_BLFT_BTREE, &into);
        } else {
                return EIO;
        }
        if (error == 0)
                error = stage_orphan_image(s, plan, from_block, XFS_BLOCK_SIZE, XFS_BLFT_BTREE, &from);
        if (error != 0)
                return error;
        uint32_t into_agb = right != NULL_AGINO ? (uint32_t)((node_block - ag_start) / fs_step) : left;
        uint32_t from_agb = (uint32_t)((from_block - ag_start) / fs_step);
        unsigned into_count = xfs_be16(into + 6), from_count = xfs_be16(from + 6);
        uint32_t next = xfs_be32(from + 12);

        if (xfs_be32(into) != XFS_IBT_MAGIC || xfs_be16(into + 4) != level ||
            xfs_be32(from) != XFS_IBT_MAGIC || xfs_be16(from + 4) != level ||
            xfs_be32(into + 12) != from_agb || xfs_be32(from + 8) != into_agb ||
            into_count + from_count > INOBT_NODE_MAX)
                return EIO;
        if (next != NULL_AGINO) {
                unsigned char *after;

                error = stage_orphan_image(s, plan, ag_start + (uint64_t)next * fs_step,
                    XFS_BLOCK_SIZE, XFS_BLFT_BTREE, &after);
                if (error != 0)
                        return error;
                store_be32(after + 8, into_agb);
        }
        memcpy(into + INOBT_HEADER + into_count * 4, from + INOBT_HEADER, from_count * 4);
        memcpy(into + INOBT_HEADER + (INOBT_NODE_MAX + into_count) * 4,
            from + INOBT_HEADER + INOBT_NODE_MAX * 4, from_count * 4);
        set_inode_node_count(into, level, into_count + from_count);
        store_be32(into + 12, next);
        error = remove_orphan_inode_child(s, plan, ag_start, agi, &gone_path, level + 1, scratch);
        if (error != 0)
                return error;
        return retire_orphan_inode_tree_block(s, plan, ag_start, from_agb);
}

/*
 * Remove the pointer to path->block[level - 1] from its parent. A root
 * left with one child gives way to that child. Any other node that falls
 * below its minimum borrows an entry from a sibling or merges with one.
 */
static int
remove_orphan_inode_child(const struct buffer_scan *s, struct xfs_replay_orphans *plan,
    uint64_t ag_start, unsigned char *agi, const struct orphan_inode_path *path,
    unsigned level, unsigned char *scratch)
{
        const unsigned fs_step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        unsigned depth = xfs_be32(agi + 24);
        unsigned char *node;
        int error;

        if (level == 0 || level >= depth)
                return EIO;
        error = stage_orphan_image(s, plan, path->block[level], XFS_BLOCK_SIZE, XFS_BLFT_BTREE, &node);
        if (error != 0)
                return error;
        unsigned char *keys = node + INOBT_HEADER, *ptrs = keys + INOBT_NODE_MAX * 4;
        unsigned count = xfs_be16(node + 6);
        unsigned slot = (path->key_offset[level] - INOBT_HEADER) / 4;

        if (xfs_be32(node) != XFS_IBT_MAGIC || xfs_be16(node + 4) != level || count < 2 ||
            count > INOBT_NODE_MAX || slot >= count ||
            ag_start + (uint64_t)xfs_be32(ptrs + slot * 4) * fs_step != path->block[level - 1])
                return EIO;
        if (level == depth - 1 && count == 2) {
                uint32_t root_agb = xfs_be32(agi + 20);

                store_be32(agi + 20, xfs_be32(ptrs + (1 - slot) * 4));
                store_be32(agi + 24, depth - 1);
                return retire_orphan_inode_tree_block(s, plan, ag_start, root_agb);
        }
        size_t bytes = (count - slot - 1) * 4;

        memmove(keys + slot * 4, keys + (slot + 1) * 4, bytes);
        memmove(ptrs + slot * 4, ptrs + (slot + 1) * 4, bytes);
        store_be32(keys + (count - 1) * 4, 0);
        store_be32(ptrs + (count - 1) * 4, 0);
        set_inode_node_count(node, level, count - 1);
        if (level == depth - 1)
                return 0;
        if (slot == 0) {
                error = update_orphan_inode_keys(s, plan, path, level + 1, depth, xfs_be32(keys));
                if (error != 0)
                        return error;
        }
        if (count - 1 >= INOBT_NODE_MIN)
                return 0;
        error = borrow_orphan_inode_child(s, plan, ag_start, agi, path, level, node, scratch);
        if (error != ENOENT)
                return error;
        return merge_orphan_inode_nodes(s, plan, ag_start, agi, path, level, node, scratch);
}

static int
merge_orphan_inode_pair(const struct buffer_scan *s, struct xfs_replay_orphans *plan,
    uint64_t ag_start, unsigned char *agi, const struct orphan_inode_path *left_path,
    const struct orphan_inode_path *right_path, unsigned char *scratch)
{
        const unsigned fs_step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        uint32_t left_agb = (uint32_t)((left_path->block[0] - ag_start) / fs_step);
        uint32_t right_agb = (uint32_t)((right_path->block[0] - ag_start) / fs_step);
        unsigned char *left, *right;
        int error = stage_orphan_image(s, plan, left_path->block[0], XFS_BLOCK_SIZE,
            XFS_BLFT_BTREE, &left);

        if (error == 0)
                error = stage_orphan_image(s, plan, right_path->block[0], XFS_BLOCK_SIZE, XFS_BLFT_BTREE, &right);
        if (error != 0)
                return error;
        unsigned left_count = xfs_be16(left + 6), right_count = xfs_be16(right + 6);
        uint32_t next_agb = xfs_be32(right + 12);

        if (left_count + right_count > INOBT_LEAF_MAX || xfs_be32(left + 12) != right_agb ||
            xfs_be32(right + 8) != left_agb)
                return EIO;
        if (next_agb != NULL_AGINO) {
                unsigned char *next;

                error = stage_orphan_image(s, plan, ag_start + (uint64_t)next_agb * fs_step,
                    XFS_BLOCK_SIZE, XFS_BLFT_BTREE, &next);
                if (error != 0)
                        return error;
                store_be32(next + 8, left_agb);
        }
        memcpy(left + INOBT_HEADER + left_count * INOBT_RECORD, right + INOBT_HEADER,
            right_count * INOBT_RECORD);
        store_be32(left + 4, left_count + right_count);
        store_be32(left + 12, next_agb);
        error = remove_orphan_inode_child(s, plan, ag_start, agi, right_path, 1, scratch);
        if (error != 0)
                return error;
        return retire_orphan_inode_tree_block(s, plan, ag_start, right_agb);
}

/*
 * Merge the target leaf with a neighbour. A neighbour whose parent can
 * lose a pointer is preferred; otherwise the parents are rebalanced.
 */
static int
merge_orphan_inode_leaves(const struct buffer_scan *s, struct xfs_replay_orphans *plan,
    uint64_t ag_start, unsigned char *agi, const struct orphan_inode_path paths[INOBT_PATHS],
    unsigned char *scratch)
{
        unsigned depth = xfs_be32(agi + 24);
        const unsigned sides[] = { INOBT_LEFT, INOBT_RIGHT };

        for (unsigned pass = 0; pass < 2; pass++) {
                for (unsigned i = 0; i < 2; i++) {
                        unsigned side = sides[i];
                        const struct orphan_inode_path *left = &paths[side == INOBT_LEFT ? side : INOBT_TARGET];
                        const struct orphan_inode_path *right = &paths[side == INOBT_RIGHT ? side : INOBT_TARGET];

                        if (!paths[side].found)
                                continue;
                        if (pass == 0 && depth > 2) {
                                const unsigned char *parent;
                                int error = view_orphan_tree_block(s, plan, right->block[1], scratch, &parent);

                                if (error != 0)
                                        return error;
                                if (xfs_be16(parent + 6) <= INOBT_NODE_MIN)
                                        continue;
                        }
                        return merge_orphan_inode_pair(s, plan, ag_start, agi, left, right, scratch);
                }
        }
        return EOPNOTSUPP;
}

static int
release_orphan_chunk(const struct buffer_scan *s, struct xfs_replay_orphans *plan,
    unsigned char *agi, unsigned char *tree, unsigned char *record, uint64_t tree_block,
    uint64_t ag_start, unsigned char *scratch, const uint64_t *internal, size_t internal_count)
{
        const struct xfs_recovery *r = s->r;
        const unsigned fs_step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        unsigned count = xfs_be16(tree + 6), blocks = 64u >> r->inop_shift;
        uint32_t first = xfs_be32(record), agb = first >> r->inop_shift;
        uint64_t chunk = ag_start + (uint64_t)agb * fs_step;
        uint64_t ag = ag_start / ((uint64_t)r->ag_blocks * fs_step);
        uint64_t first_ino = (ag << (r->ag_shift + r->inop_shift)) | first;
        uint64_t fsb = (ag << r->ag_shift) | agb;
        unsigned depth = xfs_be32(agi + 24);
        uint32_t old_key = xfs_be32(tree + INOBT_HEADER);
        uint32_t right = xfs_be32(tree + 12), left = xfs_be32(tree + 8);
        struct orphan_inode_path paths[INOBT_PATHS] = {
                [INOBT_TARGET] = { .block = { tree_block } },
                [INOBT_RIGHT] = { .block = { right == NULL_AGINO ? UINT64_MAX : ag_start + (uint64_t)right * fs_step } },
                [INOBT_LEFT] = { .block = { left == NULL_AGINO ? UINT64_MAX : ag_start + (uint64_t)left * fs_step } }
        };
        int error = check_orphan_inode_tree(s, plan, agi, ag_start, agb, scratch, paths);

        if (error != 0)
                return error;
        if (depth == 1 && count <= 1)
                return EOPNOTSUPP;
        for (size_t i = 0; i < internal_count; i++)
                if (internal[i] >= first_ino && internal[i] - first_ino < 64)
                        return EIO;
        error = discard_retired_inode_images(plan, chunk, blocks * fs_step);

        if (error != 0)
                return error;

        error = queue_orphan_retirement(s, plan, fsb, blocks);
        if (error != 0)
                return error;
        plan->released_chunks++;
        unsigned char *last = tree + count * INOBT_RECORD;

        memmove(record, record + INOBT_RECORD, (size_t)(last - record));
        memset(last, 0, INOBT_RECORD);
        store_be32(tree + 4, count - 1);
        if (depth > 1 && count == INOBT_LEAF_MAX / 2) {
                error = borrow_orphan_inode_record(s, plan, tree, paths, depth, scratch);
                if (error != 0 && error != ENOENT)
                        return error;
        }
        int merge = error == ENOENT;
        uint32_t new_key = xfs_be32(tree + INOBT_HEADER);

        if (new_key != old_key) {
                error = update_orphan_inode_keys(s, plan, &paths[INOBT_TARGET], 1, depth, new_key);
                if (error != 0)
                        return error;
        }
        if (merge) {
                error = merge_orphan_inode_leaves(s, plan, ag_start, agi, paths, scratch);
                if (error != 0)
                        return error;
                plan->moved_inode_records = 1;
        }
        store_be32(agi + 16, xfs_be32(agi + 16) - 64);
        store_be32(agi + 28, xfs_be32(agi + 28) - 63);
        return 0;
}

static int
reclaim_orphan_inode(const struct buffer_scan *s, struct xfs_replay_orphans *plan,
    uint64_t ag_start, const struct unlinked_inode *member, unsigned char *scratch,
    const uint64_t *internal, size_t internal_count)
{
        const struct xfs_recovery *r = s->r;
        const unsigned ss = r->log_sector_step * r->dev->bd_secsize;
        const unsigned fs_step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        unsigned char *agi, *tree, *block;
        uint64_t agi_block = ag_start + 2 * (ss / XFS_LOG_BASIC);
        uint64_t record_block = member->record_block;
        int error = stage_orphan_image(s, plan, agi_block, ss, XFS_BLFT_AGI, &agi);

        if (error != 0)
                return error;
        unsigned depth = xfs_be32(agi + 24);

        /* Redistribution and merges can move a pending orphan to another leaf. */
        if (depth == 1 || plan->moved_inode_records) {
                uint32_t child = xfs_be32(agi + 20), length = xfs_be32(agi + 12);

                for (unsigned level = depth; level-- > 1;) {
                        uint64_t node_block = ag_start + (uint64_t)child * fs_step;
                        const unsigned char *node = find_orphan_tree_image(plan, node_block);

                        if (child >= length)
                                return EIO;
                        if (node == NULL) {
                                error = read_afterimage(s, node_block, XFS_BLOCK_SIZE, scratch);
                                if (error != 0)
                                        return error;
                                node = scratch;
                        }
                        if (xfs_inobt_lookup(node, level, r->inop_shift, length,
                            member->agino, &child) != XFS_INOBT_CHILD)
                                return EIO;
                }
                if (child >= length)
                        return EIO;
                record_block = ag_start + (uint64_t)child * fs_step;
        }
        error = stage_orphan_image(s, plan, record_block, XFS_BLOCK_SIZE, XFS_BLFT_BTREE, &tree);
        if (error != 0)
                return error;
        uint32_t position;

        if (xfs_inobt_lookup(tree, 0, r->inop_shift, xfs_be32(agi + 12), member->agino,
            &position) != XFS_INOBT_ALLOCATED)
                return EIO;
        unsigned char *record = tree + position;
        uint32_t first = xfs_be32(record), free = xfs_be32(record + 4);
        uint32_t agb = first >> r->inop_shift;
        unsigned chunk_blocks = 64u >> r->inop_shift;
        uint64_t ag = ag_start / (r->ag_blocks * (uint64_t)fs_step);
        uint64_t chunk = ag_start + (uint64_t)agb * fs_step;

        if (member->agino < first || member->agino - first >= 64 ||
            !valid_intent_extent(r, (ag << r->ag_shift) | agb, chunk_blocks) ||
            (record_block >= chunk && record_block - chunk < chunk_blocks * fs_step))
                return EIO;
        uint64_t mask = UINT64_C(1) << (member->agino - first);
        uint64_t bitmap = xfs_be64(record + 8);
        uint32_t ifree = xfs_be32(agi + 28);
        unsigned char *head = agi + XFS_AGI_UNLINK + 4 * member->bucket;

        if ((bitmap & mask) != 0 || member->agino != xfs_be32(head) ||
            ifree >= xfs_be32(agi + 16))
                return EIO;
        if (free == 63) {
                block = scratch;
                error = read_afterimage(s, member->inode_block, XFS_BLOCK_SIZE, block);
        } else {
                error = stage_orphan_image(s, plan, member->inode_block, XFS_BLOCK_SIZE,
                    XFS_BLFT_DINO, &block);
        }
        if (error != 0)
                return error;
        unsigned char *inode = block + member->inode_offset;
        unsigned mode = xfs_be16(inode + 2) & S_IFMT;

        /*
         * Behaviour flags such as preallocation, which stock prototype files
         * carry, do not change what freeing releases. Realtime data is not
         * in the data device, so its extents cannot be freed here.
         */
        if ((mode != S_IFREG && mode != S_IFLNK && mode != S_IFDIR && !special_inode_mode(mode)) ||
            (xfs_be16(inode + 90) & XFS_DIFLAG_REALTIME) != 0)
                return EOPNOTSUPP;
        if (mode == S_IFREG && inode[5] != XFS_EXTENTS && inode[5] != XFS_BTREE)
                return EOPNOTSUPP;
        for (unsigned i = 0; i < XFS_BLOCK_SIZE; i += r->inode_size)
                if (xfs_be16(block + i) != XFS_INODE_MAGIC || block[i + 4] != 2)
                        return EOPNOTSUPP;
        uint64_t ino = (ag << (r->ag_shift + r->inop_shift)) | member->agino;

        error = collect_orphan_forks(s, plan, inode, mode, ino);
        if (error != 0)
                return error;
        store_be32(head, member->next);
        plan->reclaimed++;
        if (free == 63)
                return release_orphan_chunk(s, plan, agi, tree, record, record_block,
                    ag_start, scratch, internal, internal_count);
        store_be32(record + 4, free + 1);
        store_be64(record + 8, bitmap | mask);
        store_be32(agi + 28, ifree + 1);
        if (inode[5] != XFS_LOCAL)
                memset(inode + 56, 0, 8);
        inode[2] = inode[3] = 0;
        inode[5] = XFS_EXTENTS;
        if (inode[82] != 0) {
                inode[82] = 0;
                inode[83] = XFS_EXTENTS;
        }
        if (++inode[31] == 0)
                inode[30]++;
        memset(inode + 64, 0, 18);
        inode[90] = inode[91] = 0;
        store_be32(inode + 92, xfs_be32(inode + 92) + 1);
        store_be32(inode + XFS_DINODE_CORE, NULL_AGINO);
        return 0;
}

static int
intent_overlaps_inode_space(const struct buffer_scan *s, uint64_t fsb, unsigned blocks)
{
        if (!s->keep_extents)
                return 0;
        int retiring = 0;

        if (s->orphan_preflight != NULL) {
                const struct xfs_replay_orphans *plan = s->orphan_preflight;

                for (size_t i = 0; i < plan->retired_count; i++)
                        if (plan->retired[i].fsb == fsb && plan->retired[i].blocks == blocks)
                                retiring = 1;
        }
        for (unsigned i = 0; i < REPLAY_BUCKETS; i++) {
                for (const struct active_intent *intent = s->intent[i];
                    intent != NULL; intent = intent->next) {
                        const unsigned char *p = intent->extents;

                        for (uint32_t n = 0; n < intent->count; n++, p += intent->stride) {
                                uint64_t start = xfs_le64(p);
                                unsigned length = xfs_le32(p + 8);

                                if (retiring && start == fsb && length == blocks)
                                        continue;
                                if (start < fsb + blocks && fsb < start + length)
                                        return 1;
                        }
                }
        }
        return 0;
}

static int
check_inode_allocation(const struct buffer_scan *s, uint64_t ag_start,
    uint32_t ag_length, uint32_t block, unsigned depth, uint32_t agino,
    unsigned char *scratch, struct unlinked_inode *member)
{
        const struct xfs_recovery *r = s->r;
        const unsigned fs_step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        const unsigned sectsize = r->log_sector_step * r->dev->bd_secsize;
        const uint64_t ag_fsb = (ag_start / ((uint64_t)r->ag_blocks * fs_step)) << r->ag_shift;

        if (depth == 0 || depth > 8)
                return EIO;
        while (depth-- != 0) {
                if (block >= ag_length || (uint64_t)block * XFS_BLOCK_SIZE < 4 * sectsize ||
                    intent_overlaps_inode_space(s, ag_fsb | block, 1))
                        return EIO;
                uint64_t tree_block = ag_start + (uint64_t)block * fs_step;
                int error = read_afterimage(s, tree_block, XFS_BLOCK_SIZE, scratch);

                if (error != 0)
                        return error;
                enum xfs_inobt_result result = xfs_inobt_lookup(scratch, depth,
                    r->inop_shift, ag_length, agino, &block);

                if (result != XFS_INOBT_CHILD) {
                        if (result != (member == NULL ? XFS_INOBT_FREE : XFS_INOBT_ALLOCATED))
                                return EIO;
                        const unsigned char *record = scratch + block;
                        uint32_t first = xfs_be32(record);
                        uint64_t bitmap = xfs_be64(record + 8);
                        unsigned free = 0;

                        if ((first & ((1u << r->inop_shift) - 1)) != 0 ||
                            (uint64_t)first + 64 > (uint64_t)ag_length << r->inop_shift ||
                            intent_overlaps_inode_space(s, ag_fsb | (first >> r->inop_shift),
                                64u >> r->inop_shift))
                                return EIO;
                        for (; bitmap != 0; bitmap &= bitmap - 1)
                                free++;
                        if (free != xfs_be32(record + 4))
                                return EIO;
                        if (member != NULL)
                                member->record_block = tree_block;
                        return 0;
                }
        }
        return EIO;
}

static int
scan_unlinked(const struct buffer_scan *s, const unsigned char *agi, uint64_t ag_start,
    const uint64_t *internal, size_t internal_count, unsigned char *scratch, int *pending,
    struct xfs_replay_orphans *plan)
{
        const struct xfs_recovery *r = s->r;
        const unsigned sectsize = r->log_sector_step * r->dev->bd_secsize;
        const unsigned step = sectsize / XFS_LOG_BASIC;
        const uint32_t ag_length = xfs_be32(agi + 12), ibt = xfs_be32(agi + 20);
        const unsigned depth = xfs_be32(agi + 24);
        const uint32_t allocated = xfs_be32(agi + 16) - xfs_be32(agi + 28);
        const uint32_t agno = xfs_be32(agi + 8);
        const unsigned agino_shift = r->ag_shift + r->inop_shift;
        const uint64_t agino_mask = (UINT64_C(1) << agino_shift) - 1;
        uint32_t heads[XFS_AGI_BUCKETS];
        uint64_t visited = 0;

        /* Reading a chain can reuse the scratch block containing the AGI. */
        for (unsigned i = 0; i < XFS_AGI_BUCKETS; i++)
                heads[i] = xfs_be32(agi + XFS_AGI_UNLINK + i * 4);
        for (unsigned i = 0; i < XFS_AGI_BUCKETS; i++) {
                uint32_t agino = heads[i], anchor = agino;
                uint64_t span = 1, steps = 0;

                while (agino != NULL_AGINO) {
                        uint64_t offset = (uint64_t)agino * r->inode_size;
                        const unsigned char *sector;

                        if (agino % XFS_AGI_BUCKETS != i || offset < 4 * sectsize ||
                            offset >= (uint64_t)ag_length * XFS_BLOCK_SIZE ||
                            ++visited > allocated)
                                return EIO;
                        for (size_t j = 0; j < internal_count; j++)
                                if ((internal[j] >> agino_shift) == agno &&
                                    (internal[j] & agino_mask) == agino)
                                        return EIO;
                        int error = recovery_sector(s, ag_start + offset / sectsize * step,
                            scratch, &sector);

                        if (error != 0)
                                return error;
                        const unsigned char *inode = sector + offset % sectsize;

                        if (xfs_be16(inode) != XFS_INODE_MAGIC || inode[4] != 2 ||
                            xfs_be16(inode + 2) == 0 || xfs_be32(inode + 16) != 0)
                                return EIO;
                        struct unlinked_inode member = {
                                .agino = agino, .next = xfs_be32(inode + XFS_DINODE_CORE),
                                .bucket = i, .inode_offset = offset % XFS_BLOCK_SIZE,
                                .inode_block = ag_start + offset / XFS_BLOCK_SIZE *
                                    (XFS_BLOCK_SIZE / XFS_LOG_BASIC)
                        };

                        error = check_inode_allocation(s, ag_start, ag_length, ibt, depth,
                            agino, scratch, &member);
                        if (error != 0)
                                return error;
                        if (member.next == anchor)
                                return EIO;
                        if (plan != NULL) {
                                error = reclaim_orphan_inode(s, plan, ag_start, &member, scratch,
                                    internal, internal_count);
                                if (error != 0)
                                        return error;
                        }
                        /* Brent's cycle check requires no second inode read. */
                        if (++steps == span) {
                                anchor = member.next;
                                span *= 2;
                                steps = 0;
                        }
                        agino = member.next;
                }
        }
        if (visited != 0)
                *pending = 1;
        return 0;
}

static int
scan_ag_headers(const struct buffer_scan *s, unsigned char *scratch, uint64_t counts[3],
    const uint64_t *internal, size_t internal_count, struct xfs_replay_orphans *plan,
    int *pending_orphans)
{
        const struct xfs_recovery *r = s->r;
        const unsigned size = r->log_sector_step * r->dev->bd_secsize;
        const unsigned step = size / XFS_LOG_BASIC;
        const unsigned fs_step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        const uint64_t fs_blocks = volume_basic_blocks(r) / fs_step;

        for (uint32_t ag = 0; ag < r->ag_count; ag++) {
                uint64_t start = (uint64_t)ag * r->ag_blocks;
                uint32_t length = fs_blocks - start < r->ag_blocks ?
                    (uint32_t)(fs_blocks - start) : r->ag_blocks;
                uint64_t block = start * fs_step;
                const unsigned char *agi, *agf;
                int error;

                if ((uint64_t)length * fs_step < 4 * step)
                        return EIO;
                error = recovery_sector(s, block + 2 * step, scratch, &agi);
                if (error != 0)
                        return error;
                uint32_t inodes = xfs_be32(agi + 16), ifree = xfs_be32(agi + 28);

                if (xfs_be32(agi) != XFS_AGI_MAGIC || xfs_be32(agi + 4) != 1 ||
                    xfs_be32(agi + 8) != ag || xfs_be32(agi + 12) != length ||
                    inodes > ((uint64_t)length << r->inop_shift) || ifree > inodes)
                        return EIO;
                error = scan_unlinked(s, agi, block, internal, internal_count, scratch,
                    pending_orphans, plan);
                if (error != 0)
                        return error;

                if (!r->lazy_counts)
                        continue;
                error = recovery_sector(s, block + step, scratch, &agf);
                if (error != 0)
                        return error;
                unsigned slots = size / 4;
                uint32_t first = xfs_be32(agf + 40), last = xfs_be32(agf + 44);
                uint32_t fl = xfs_be32(agf + 48), free = xfs_be32(agf + 52);
                uint64_t ag_free = (uint64_t)free + fl + xfs_be32(agf + 60);

                if (xfs_be32(agf) != AGF_MAGIC || xfs_be32(agf + 4) != 1 ||
                    xfs_be32(agf + 8) != ag || xfs_be32(agf + 12) != length ||
                    first >= slots || last >= slots || fl > slots ||
                    (first + fl + slots - 1) % slots != last ||
                    ag_free > length || xfs_be32(agf + 56) > free)
                        return EIO;
                counts[0] += inodes;
                counts[1] += ifree;
                counts[2] += ag_free;
        }
        return 0;
}

static int
check_logged_inode_frees(const struct buffer_scan *s, unsigned char *scratch,
    const uint64_t *internal, size_t internal_count)
{
        const struct xfs_recovery *r = s->r;
        const unsigned size = r->log_sector_step * r->dev->bd_secsize;
        const uint64_t ag_sectors = (uint64_t)r->ag_blocks * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);

        for (unsigned slot = 0; slot < REPLAY_BUCKETS; slot++) {
                for (const struct replay_sector *p = s->staged[slot]; p != NULL; p = p->next) {
                        if (p->freed_inodes == 0)
                                continue;
                        uint64_t ag = p->block / ag_sectors, ag_start = ag * ag_sectors;
                        const unsigned char *agi;
                        int error = recovery_sector(s, ag_start + 2 * (size / XFS_LOG_BASIC),
                            scratch, &agi);

                        if (error != 0)
                                return error;
                        uint32_t length = xfs_be32(agi + 12), free = xfs_be32(agi + 28);
                        uint32_t root = xfs_be32(agi + 20), depth = xfs_be32(agi + 24);

                        for (unsigned i = 0; i * r->inode_size < size; i++) {
                                const unsigned char *inode = p->data + i * r->inode_size;

                                /* A later replayed allocation can have reused this inode. */
                                if (!(p->freed_inodes & (1u << i)) || xfs_be16(inode + 2) != 0)
                                        continue;
                                uint64_t agino = (p->block - ag_start) * XFS_LOG_BASIC / r->inode_size + i;
                                uint64_t ino = (ag << (r->ag_shift + r->inop_shift)) | agino;

                                if (agino > UINT32_MAX || free == 0 || xfs_be16(inode) != XFS_INODE_MAGIC ||
                                    inode[4] != 2 || xfs_be32(inode + XFS_DINODE_CORE) != NULL_AGINO)
                                        return EIO;
                                for (size_t j = 0; j < internal_count; j++)
                                        if (ino == internal[j])
                                                return EIO;
                                error = check_inode_allocation(s, ag_start, length, root, depth,
                                    (uint32_t)agino, scratch, NULL);
                                if (error != 0)
                                        return error;
                        }
                }
        }
        return 0;
}

static int
finish_scan(struct buffer_scan *s, int deferred, struct xfs_replay_orphans *plan,
    int *pending_orphans)
{
        const struct xfs_recovery *r = s->r;
        unsigned char *scratch = kmem_alloc(XFS_BLOCK_SIZE, KM_NOSLEEP);
        unsigned char counters[24];
        const unsigned char *sb;
        uint64_t counts[3] = { 0 }, old[3];
        int error;

        if (scratch == NULL)
                return ENOMEM;
        error = recovery_sector(s, 0, scratch, &sb);
        if (error != 0)
                goto out;
        uint32_t features = xfs_be32(sb + 200) | xfs_be32(sb + 204);
        uint32_t magic = r->format == XFS_LOG_BELKA_LE ? XFS_SB_BELKA : XFS_SB_MAGIC;

        if (xfs_be32(sb) != magic || (xfs_be16(sb + 100) & 15u) != 4 ||
            xfs_be64(sb + 8) != volume_basic_blocks(r) / (XFS_BLOCK_SIZE / XFS_LOG_BASIC) ||
            xfs_be32(sb + 84) != r->ag_blocks || xfs_be32(sb + 88) != r->ag_count ||
            !!(features & XFS_V4_LAZYSB) != r->lazy_counts) {
                error = EIO;
                goto out;
        }
        if (plan != NULL && (xfs_be16(sb + 176) != 0 || xfs_be64(sb + 16) != 0 ||
            sb[192] != r->dir_shift || !!(features & XFS_V4_FTYPE) != r->ftype)) {
                error = EOPNOTSUPP;
                goto out;
        }
        for (unsigned i = 0; i < 3; i++)
                old[i] = xfs_be64(sb + 128 + i * 8);
        const uint64_t internal[] = {
                xfs_be64(sb + 56), xfs_be64(sb + 64), xfs_be64(sb + 72),
                xfs_be64(sb + 160), xfs_be64(sb + 168)
        };

        error = scan_ag_headers(s, scratch, counts, internal,
            sizeof(internal) / sizeof(internal[0]), plan, pending_orphans);
        if (error == 0)
                error = check_logged_inode_frees(s, scratch, internal, sizeof(internal) / sizeof(internal[0]));
        if (error != 0)
                goto out;
        /* An extent checkpoint leaves the validated orphan chains for a later pass. */
        if (*pending_orphans && !deferred && plan == NULL) {
                error = EOPNOTSUPP;
                goto out;
        }
        if (plan != NULL) {
                if (plan->reclaimed == 0) {
                        error = ENOENT;
                } else if (!r->lazy_counts) {
                        unsigned char *primary;
                        unsigned ss = r->log_sector_step * r->dev->bd_secsize;
                        uint64_t removed = plan->released_chunks * 64;

                        if (old[1] > old[0] || plan->reclaimed > old[0] - old[1] ||
                            removed > old[1] + plan->reclaimed) {
                                error = EIO;
                                goto out;
                        }
                        error = stage_orphan_image(s, plan, 0, ss, XFS_BLFT_SB, &primary);
                        if (error == 0) {
                                store_be64(primary + 128, old[0] - removed);
                                store_be64(primary + 136, old[1] + plan->reclaimed - removed);
                        }
                }
                goto out;
        }
        if (!r->lazy_counts)
                goto out;
        if (counts[0] == 0) {
                error = EIO;
                goto out;
        }
        if (!deferred && (counts[0] != old[0] || counts[1] != old[1] ||
            counts[2] != old[2])) {
                for (unsigned i = 0; i < 3; i++) {
                        store_be32(counters + i * 8, (uint32_t)(counts[i] >> 32));
                        store_be32(counters + i * 8 + 4, (uint32_t)counts[i]);
                }
                error = stage_bytes(s, 0, 128, counters, sizeof(counters));
        }
out:
        kmem_free(scratch, XFS_BLOCK_SIZE);
        return error;
}

static struct replay_sector *
sort_sectors(struct replay_sector *first)
{
        struct replay_sector *slow = first, *fast = first;
        struct replay_sector head = { 0 }, *last = &head;

        if (first == NULL || first->next == NULL)
                return first;
        while (fast->next != NULL && fast->next->next != NULL) {
                fast = fast->next->next;
                slow = slow->next;
        }
        struct replay_sector *right = slow->next;

        slow->next = NULL;
        first = sort_sectors(first);
        right = sort_sectors(right);
        while (first != NULL && right != NULL) {
                struct replay_sector **next = first->block < right->block ? &first : &right;

                last->next = *next;
                last = *next;
                *next = last->next;
        }
        last->next = first != NULL ? first : right;
        return head.next;
}

static int
scan_replay(struct xfs_recovery *r, struct buffer_scan *s, int deferred,
    struct xfs_replay_orphans *orphans)
{
        int error;

        s->r = r;
        r->pending_orphans = 0;
        s->keep_extents = deferred;
        s->collect_cancels = 1;
        error = xfs_recovery_walk(r, stage_checkpoint, s);
        if (error != 0)
                return error;
        r->pending_deferred = s->pending != 0;
        if (r->pending_deferred != deferred)
                return EOPNOTSUPP;
        s->collect_cancels = 0;
        s->checkpoint = 0;
        error = xfs_recovery_walk(r, stage_checkpoint, s);
        return error != 0 ? error : finish_scan(s, deferred, orphans, &r->pending_orphans);
}

static void
free_scan(struct buffer_scan *s, struct xfs_replay_buffers *plan)
{
        unsigned size = s->r->log_sector_step * s->r->dev->bd_secsize;

        for (unsigned slot = 0; slot < REPLAY_BUCKETS; slot++) {
                while (s->cancel[slot] != NULL) {
                        struct buffer_cancel *c = s->cancel[slot];

                        s->cancel[slot] = c->next;
                        kmem_free(c, sizeof(*c));
                }
                while (s->intent[slot] != NULL) {
                        struct active_intent *intent = s->intent[slot];

                        s->intent[slot] = intent->next;
                        kmem_free(intent, sizeof(*intent) + intent->extent_bytes);
                }
                while (s->staged[slot] != NULL) {
                        struct replay_sector *p = s->staged[slot];

                        s->staged[slot] = p->next;
                        if (plan != NULL) {
                                p->next = plan->sectors;
                                plan->sectors = p;
                        } else {
                                kmem_free(p, sizeof(*p) + size);
                        }
                }
        }
        kmem_free(s, sizeof(*s));
}

int
xfs_recovery_stage_buffers(struct xfs_recovery *r, struct xfs_replay_buffers **out)
{
        struct buffer_scan *s = kmem_zalloc(sizeof(*s), KM_NOSLEEP);
        struct xfs_replay_buffers *plan;
        unsigned step = r->dev->bd_secsize / XFS_LOG_BASIC;
        int error = ENOMEM;

        *out = NULL;
        r->walked = 0;
        r->counts_staged = 0;
        if (s == NULL)
                return error;
        plan = kmem_zalloc(sizeof(*plan), KM_NOSLEEP);
        if (plan == NULL) {
                kmem_free(s, sizeof(*s));
                return error;
        }
        plan->sector_size = r->log_sector_step * r->dev->bd_secsize;
        error = scan_replay(r, s, 0, NULL);
        plan->count = s->count;
        free_scan(s, plan);
        if (error == 0 && plan->count != 0) {
                if (plan->count <= SIZE_MAX / sizeof(*plan->writes))
                        plan->writes = kmem_alloc(plan->count * sizeof(*plan->writes),
                            KM_NOSLEEP);
                if (plan->writes == NULL)
                        error = ENOMEM;
        }
        if (error != 0) {
                r->walked = 0;
                xfs_recovery_free_buffers(plan);
                return error;
        }
        plan->sectors = sort_sectors(plan->sectors);
        size_t i = 0;

        for (struct replay_sector *p = plan->sectors; p != NULL; p = p->next)
                plan->writes[i++] = (struct xfs_recovery_write){
                    p->block / step, r->log_sector_step, p->data
                };
        r->needs_staging = 0;
        r->counts_staged = 1;
        *out = plan;
        return 0;
}

const struct xfs_recovery_write *
xfs_recovery_buffer_writes(const struct xfs_replay_buffers *plan, size_t *count)
{
        *count = plan->count;
        return plan->writes;
}

void
xfs_recovery_free_buffers(struct xfs_replay_buffers *plan)
{
        while (plan->sectors != NULL) {
                struct replay_sector *p = plan->sectors;

                plan->sectors = p->next;
                kmem_free(p, sizeof(*p) + plan->sector_size);
        }
        if (plan->writes != NULL)
                kmem_free(plan->writes, plan->count * sizeof(*plan->writes));
        kmem_free(plan, sizeof(*plan));
}

#define ABTB_MAGIC 0x41425442u
#define ABTC_MAGIC 0x41425443u
#define ALLOC_HEADER 16
#define ALLOC_RECORD 8
#define ALLOC_LEAF_MAX ((XFS_BLOCK_SIZE - ALLOC_HEADER) / ALLOC_RECORD)
#define ALLOC_LEAF_MIN (ALLOC_LEAF_MAX / 2)
#define ALLOC_NODE_MAX ((XFS_BLOCK_SIZE - ALLOC_HEADER) / (ALLOC_RECORD + 4))
#define ALLOC_PTR_OFFSET (ALLOC_HEADER + ALLOC_NODE_MAX * ALLOC_RECORD)
#define ALLOC_FIXED_DEPTH 3
#define FREE_AG_BUFFERS 3

struct free_leaf_image {
        uint32_t agb;
        unsigned char format[FREE_FORMAT_SIZE];
        unsigned char data[XFS_BLOCK_SIZE];
};

struct free_leaf_images {
        struct free_leaf_images *next;
        unsigned count, retired;
        struct free_leaf_image leaf[];
};

struct xfs_replay_free {
        size_t size, count;
        int remaining;
        struct free_leaf_images *leaves;
        unsigned char sb_format[FREE_FORMAT_SIZE];
        unsigned char sb[XFS_BLOCK_SIZE];
        struct xfs_log_vector vectors[];
};

struct free_ag_images {
        unsigned char format[FREE_AG_BUFFERS][FREE_FORMAT_SIZE];
        unsigned char data[FREE_AG_BUFFERS][XFS_BLOCK_SIZE];
        int agfl_dirty;
        unsigned char agfl_format[FREE_FORMAT_SIZE];
        unsigned char agfl[XFS_BLOCK_SIZE];
};

struct alloc_ag {
        uint64_t fsb, base;
        const unsigned char *agf, *agfl;
        unsigned slots;
        uint32_t inode_root;
};

struct fixed_alloc_node {
        uint64_t key, new_key, boundary;
        size_t parent;
        unsigned char *edit;
        uint32_t agb;
        unsigned count, slot, level;
        int retired;
};

struct fixed_alloc_tree {
        struct fixed_alloc_node *nodes;
        uint64_t *records;
        size_t nodes_used, nodes_cap, records_used, records_cap, leaves;
        uint32_t left[ALLOC_FIXED_DEPTH], right[ALLOC_FIXED_DEPTH];
        int by_count;
};

static int
alloc_leaf(const unsigned char *leaf, uint32_t magic)
{
        return xfs_be32(leaf) == magic && xfs_be16(leaf + 4) == 0 &&
            xfs_be16(leaf + 6) <= ALLOC_LEAF_MAX &&
            xfs_be32(leaf + 8) == UINT32_MAX && xfs_be32(leaf + 12) == UINT32_MAX;
}

static void
sift_keys(uint64_t *keys, size_t count, size_t root)
{
        uint64_t key = keys[root];

        while (root < count / 2) {
                size_t child = root * 2 + 1;

                if (child + 1 < count && keys[child] < keys[child + 1])
                        child++;
                if (key >= keys[child])
                        break;
                keys[root] = keys[child];
                root = child;
        }
        keys[root] = key;
}

static void
sort_keys(uint64_t *keys, size_t count)
{
        for (size_t root = count / 2; root != 0; root--)
                sift_keys(keys, count, root - 1);
        while (count > 1) {
                uint64_t largest = keys[0];

                count--;
                keys[0] = keys[count];
                keys[count] = largest;
                sift_keys(keys, count, 0);
        }
}

static int
check_free_ranges(const struct xfs_recovery *r, const struct alloc_ag *ag,
    const uint64_t *ranges, size_t count,
    const struct free_leaf_images *leaves, const struct fixed_alloc_tree *trees)
{
        const unsigned char *agf = ag->agf;
        const unsigned fl_first = xfs_be32(agf + 40), fl_count = xfs_be32(agf + 48);
        const unsigned children = leaves != NULL ? leaves->count :
            trees[0].nodes_used + trees[1].nodes_used - 2;
        const unsigned nreserved = 3 + children + fl_count;
        size_t bytes = nreserved * sizeof(uint64_t);
        uint64_t *reserved = kmem_alloc(bytes, KM_NOSLEEP);
        unsigned next = 0;
        int error = EIO;

        if (reserved == NULL)
                return ENOMEM;
        reserved[0] = xfs_be32(agf + 16);
        reserved[1] = xfs_be32(agf + 20);
        reserved[2] = ag->inode_root;
        if (leaves != NULL) {
                for (unsigned i = 0; i < children; i++)
                        reserved[3 + i] = leaves->leaf[i].agb;
        } else {
                unsigned used = 3;

                for (unsigned t = 0; t < 2; t++)
                        for (size_t i = 1; i < trees[t].nodes_used; i++)
                                reserved[used++] = trees[t].nodes[i].agb;
        }
        for (unsigned i = 0; i < fl_count; i++)
                reserved[3 + children + i] =
                    xfs_be32(ag->agfl + ((fl_first + i) % ag->slots) * 4);

        sort_keys(reserved, nreserved);
        for (unsigned i = 0; i < nreserved; i++)
                if (reserved[i] >= r->ag_blocks ||
                    !valid_intent_extent(r, ag->fsb | reserved[i], 1) ||
                    (i != 0 && reserved[i] == reserved[i - 1]))
                        goto out;
        for (size_t i = 0; i < count; i++) {
                uint32_t first = (uint32_t)(ranges[i] >> 32), blocks = (uint32_t)ranges[i];

                if (first >= r->ag_blocks || !valid_intent_extent(r, ag->fsb | first, blocks))
                        goto out;
                while (next < nreserved && reserved[next] < first)
                        next++;
                if (next < nreserved && reserved[next] < first + blocks)
                        goto out;
        }
        error = 0;
out:
        kmem_free(reserved, bytes);
        return error;
}

static unsigned
read_alloc_records(const unsigned char *leaf, uint64_t *ranges)
{
        const unsigned char *rec = leaf + ALLOC_HEADER;
        unsigned count = xfs_be16(leaf + 6);

        for (unsigned i = 0; i < count; i++, rec += ALLOC_RECORD)
                ranges[i] = xfs_be64(rec);
        return count;
}

static int
check_old_free_ranges(const unsigned char *agf, const uint64_t *ranges, size_t count)
{
        uint32_t ag_length = xfs_be32(agf + 12), previous = 0, longest = 0;
        uint64_t total = 0;

        for (size_t i = 0; i < count; i++) {
                uint32_t start = (uint32_t)(ranges[i] >> 32), length = (uint32_t)ranges[i];

                if (start >= ag_length || length == 0 || length > ag_length - start ||
                    (i != 0 && start <= previous))
                        return EIO;
                previous = start + length;
                total += length;
                if (length > longest)
                        longest = length;
        }
        return total == xfs_be32(agf + 52) && longest == xfs_be32(agf + 56) ? 0 : EIO;
}

/* Both input lists are sorted by starting block. */
static int
merge_free_ranges(unsigned char *agf, const uint64_t *original, size_t old_count,
    const uint64_t *pending, size_t pending_count, uint64_t *ranges, size_t *count)
{
        uint32_t end = 0, longest = 0;
        uint64_t total = 0;
        size_t merged = 0, i = 0, j = 0;

        while (i < old_count || j < pending_count) {
                uint64_t next;

                if (j == pending_count || (i < old_count && original[i] < pending[j]))
                        next = original[i++];
                else
                        next = pending[j++];
                uint32_t start = (uint32_t)(next >> 32), length = (uint32_t)next;

                if (merged != 0 && start < end)
                        return EIO;
                if (merged != 0 && start == end)
                        ranges[merged - 1] += length;
                else
                        ranges[merged++] = next;
                total += length;
                end = start + length;
                if ((uint32_t)ranges[merged - 1] > longest)
                        longest = (uint32_t)ranges[merged - 1];
        }
        store_be32(agf + 52, (uint32_t)total);
        store_be32(agf + 56, longest);
        *count = merged;
        return 0;
}

static void
write_alloc_records(unsigned char *leaf, const uint64_t *ranges, size_t count,
    int by_count)
{
        unsigned old_count = xfs_be16(leaf + 6);
        unsigned char *p = leaf + ALLOC_HEADER;

        for (size_t i = 0; i < count; i++, p += ALLOC_RECORD) {
                uint32_t high = (uint32_t)(ranges[i] >> 32), low = (uint32_t)ranges[i];

                store_be32(p, by_count ? low : high);
                store_be32(p + 4, by_count ? high : low);
        }
        if (count < old_count)
                memset(p, 0, (old_count - count) * ALLOC_RECORD);
        leaf[6] = (unsigned char)(count >> 8);
        leaf[7] = (unsigned char)count;
}

static void
sort_count_ranges(uint64_t *ranges, size_t count)
{
        for (size_t i = 0; i < count; i++)
                ranges[i] = (ranges[i] << 32) | (ranges[i] >> 32);
        sort_keys(ranges, count);
}

static void
init_alloc_block(unsigned char *block, uint32_t magic)
{
        memset(block, 0, XFS_BLOCK_SIZE);
        store_be32(block, magic);
        store_be32(block + 8, UINT32_MAX);
        store_be32(block + 12, UINT32_MAX);
}

static size_t
free_leaf_images_size(unsigned count)
{
        return sizeof(struct free_leaf_images) + count * sizeof(struct free_leaf_image);
}

static int
reserve_free_leaves(const struct xfs_recovery *r, struct xfs_replay_free *plan,
    unsigned active, unsigned retired, size_t *payload, struct free_leaf_images **out)
{
        unsigned count = active + retired;
        struct free_leaf_images *leaves;

        *payload += (size_t)active * (XFS_BLOCK_SIZE + FREE_BUFFER_OVERHEAD) +
            (size_t)retired * (XFS_LOG_OP_SIZE + FREE_FORMAT_SIZE);
        if (*payload > r->record_size)
                return ENOSPC;
        leaves = kmem_alloc(free_leaf_images_size(count), KM_NOSLEEP);
        if (leaves == NULL)
                return ENOMEM;
        leaves->count = count;
        leaves->retired = retired;
        leaves->next = plan->leaves;
        plan->leaves = leaves;
        *out = leaves;
        return 0;
}

static int
alloc_internal_root(const unsigned char *root, uint32_t magic)
{
        unsigned count = xfs_be16(root + 6);

        return xfs_be32(root) == magic && xfs_be16(root + 4) == 1 &&
            count >= 2 && count <= ALLOC_NODE_MAX &&
            xfs_be32(root + 8) == UINT32_MAX && xfs_be32(root + 12) == UINT32_MAX;
}

static int
alloc_root_children(const unsigned char *root, unsigned depth, uint32_t magic,
    unsigned *count)
{
        if (depth == 1) {
                if (!alloc_leaf(root, magic))
                        return EIO;
                *count = 0;
        } else {
                if (!alloc_internal_root(root, magic))
                        return EIO;
                *count = xfs_be16(root + 6);
        }
        return 0;
}

static int
read_alloc_children(struct buffer_scan *s, const struct alloc_ag *ag,
    const unsigned char *root, struct free_leaf_image *leaves, unsigned nleaves)
{
        const struct xfs_recovery *r = s->r;
        const unsigned fs_basic = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        const unsigned char *ptr = root + ALLOC_PTR_OFFSET;
        uint32_t magic = xfs_be32(root), left = UINT32_MAX;

        for (unsigned i = 0; i < nleaves; i++) {
                uint32_t agb = xfs_be32(ptr + i * 4);
                uint32_t right = i + 1 < nleaves ? xfs_be32(ptr + (i + 1) * 4) : UINT32_MAX;
                unsigned char *leaf = leaves[i].data;
                const unsigned char *key = root + ALLOC_HEADER + i * ALLOC_RECORD;

                if (agb >= r->ag_blocks || !valid_intent_extent(r, ag->fsb | agb, 1))
                        return EIO;
                int error = read_afterimage(s, (ag->base + agb) * fs_basic,
                    XFS_BLOCK_SIZE, leaf);

                if (error != 0)
                        return error;
                unsigned count = xfs_be16(leaf + 6);

                if (xfs_be32(leaf) != magic || xfs_be16(leaf + 4) != 0 ||
                    count < ALLOC_LEAF_MIN || count > ALLOC_LEAF_MAX ||
                    xfs_be32(leaf + 8) != left || xfs_be32(leaf + 12) != right ||
                    xfs_be32(key) != xfs_be32(leaf + ALLOC_HEADER) ||
                    (magic == ABTC_MAGIC && xfs_be32(key + 4) !=
                        xfs_be32(leaf + ALLOC_HEADER + 4)))
                        return EIO;
                leaves[i].agb = agb;
                left = agb;
        }
        return 0;
}

static int
check_count_tree(const unsigned char *root, const struct free_leaf_image *leaves,
    unsigned nleaves, const uint64_t *keys, size_t count)
{
        size_t used = 0;
        unsigned blocks = nleaves == 0 ? 1 : nleaves;

        for (unsigned i = 0; i < blocks; i++) {
                const unsigned char *leaf = nleaves == 0 ? root : leaves[i].data;
                const unsigned char *rec = leaf + ALLOC_HEADER;
                unsigned nr = xfs_be16(leaf + 6);

                if (nr > count - used)
                        return EIO;
                for (unsigned j = 0; j < nr; j++, rec += ALLOC_RECORD) {
                        uint64_t key = (uint64_t)xfs_be32(rec + 4) << 32 | xfs_be32(rec);

                        if (key != keys[used++])
                                return EIO;
                }
        }
        return used == count ? 0 : EIO;
}

/* Keep as many children as possible without violating leaf occupancy. */
static int
alloc_leaf_count(size_t records, unsigned old, unsigned *out)
{
        size_t min = (records + ALLOC_LEAF_MAX - 1) / ALLOC_LEAF_MAX;
        size_t max = records / ALLOC_LEAF_MIN;

        /* Keep a root leaf that fits, and collapse underfull internal roots. */
        if (records <= ALLOC_LEAF_MAX && (old == 0 || max < 2)) {
                *out = 0;
                return 0;
        }
        if (min < 2)
                min = 2;
        if (max > ALLOC_NODE_MAX)
                max = ALLOC_NODE_MAX;
        if (min > max)
                return EOPNOTSUPP;
        *out = old < min ? (unsigned)min : old > max ? (unsigned)max : old;
        return 0;
}

static void
resize_alloc_leaves(unsigned char *root, const struct free_leaf_image *old,
    unsigned old_count, struct free_leaf_image *leaves, unsigned nleaves,
    const struct alloc_ag *ag, unsigned *first, const uint64_t *ranges,
    size_t count, int by_count)
{
        uint32_t magic = xfs_be32(root);

        if ((old_count == 0) != (nleaves == 0))
                init_alloc_block(root, magic);
        if (nleaves == 0) {
                write_alloc_records(root, ranges, count, by_count);
                return;
        }
        for (unsigned i = 0; i < nleaves; i++) {
                struct free_leaf_image *leaf = &leaves[i];

                if (i < old_count) {
                        leaf->agb = old[i].agb;
                        memcpy(leaf->data, old[i].data, XFS_BLOCK_SIZE);
                } else {
                        leaf->agb = xfs_be32(ag->agfl + *first * 4);
                        *first = (*first + 1) % ag->slots;
                        init_alloc_block(leaf->data, magic);
                }
        }
        store_be32(root + 4, (1u << 16) | nleaves);
        for (unsigned i = 0; i < nleaves; i++) {
                size_t nr = count / (nleaves - i);
                unsigned char *leaf = leaves[i].data;
                uint32_t left = i == 0 ? UINT32_MAX : leaves[i - 1].agb;
                uint32_t right = i + 1 == nleaves ? UINT32_MAX : leaves[i + 1].agb;

                store_be32(leaf + 8, left);
                store_be32(leaf + 12, right);
                write_alloc_records(leaf, ranges, nr, by_count);
                memcpy(root + ALLOC_HEADER + i * ALLOC_RECORD,
                    leaf + ALLOC_HEADER, ALLOC_RECORD);
                store_be32(root + ALLOC_PTR_OFFSET + i * 4, leaves[i].agb);
                ranges += nr;
                count -= nr;
        }
        for (unsigned i = nleaves; i < old_count; i++) {
                memset(root + ALLOC_HEADER + i * ALLOC_RECORD, 0, ALLOC_RECORD);
                store_be32(root + ALLOC_PTR_OFFSET + i * 4, 0);
        }
}

static void
append_agfl_block(unsigned char *agfl, unsigned slots, unsigned *last, uint32_t block)
{
        *last = (*last + 1) % slots;
        store_be32(agfl + *last * 4, block);
}

/* Take from the largest preexisting range, breaking ties by block number. */
static unsigned
refill_agfl(unsigned char *agfl, unsigned slots, unsigned *last,
    uint64_t *original, size_t *count, unsigned needed)
{
        uint32_t available = 0;
        size_t chosen = 0;

        for (size_t i = 0; i < *count; i++) {
                uint32_t length = (uint32_t)original[i];

                if (length > available) {
                        available = length;
                        chosen = i;
                }
        }
        if (available == 0)
                return 0;
        uint32_t start = (uint32_t)(original[chosen] >> 32);
        unsigned moved = needed < available ? needed : available;

        if (moved == available) {
                (*count)--;
                memmove(original + chosen, original + chosen + 1,
                    (*count - chosen) * sizeof(*original));
        } else {
                original[chosen] = (uint64_t)(start + moved) << 32 | (available - moved);
        }
        for (unsigned i = 0; i < moved; i++)
                append_agfl_block(agfl, slots, last, start + i);
        return moved;
}

static void
retire_alloc_leaves(unsigned char *agfl, unsigned slots, unsigned *last,
    const struct free_leaf_image *old, unsigned first, unsigned count,
    struct free_leaf_image **retired)
{
        for (unsigned i = first; i < count; i++) {
                append_agfl_block(agfl, slots, last, old[i].agb);
                (*retired)->agb = old[i].agb;
                (*retired)++;
        }
}

static int rewrite_deep_alloc(struct buffer_scan *, const struct alloc_ag *,
    struct free_ag_images *, const uint64_t *, size_t, struct xfs_replay_free *,
    uint64_t *, size_t *);

static int
rewrite_alloc_trees(struct buffer_scan *s, const struct alloc_ag *ag,
    struct free_ag_images *images, const uint64_t *pending_ranges, size_t pending,
    struct xfs_replay_free *plan, uint64_t *freed, size_t *payload,
    struct free_leaf_images **out)
{
        unsigned char *agf = images->data[0], *bno = images->data[1], *cnt = images->data[2];
        const unsigned sector_size = ag->slots * 4;
        unsigned first = xfs_be32(agf + 40), last = xfs_be32(agf + 44);
        unsigned fl_count = xfs_be32(agf + 48), nbno, ncnt, new_bno, new_cnt;
        const uint32_t old_free = xfs_be32(agf + 52), old_longest = xfs_be32(agf + 56);
        struct alloc_ag staged_ag = *ag;
        uint64_t *ranges = NULL, *original;
        size_t old_count = 0, count;
        unsigned taken;
        int error, grow_roots = 0;

        error = alloc_root_children(bno, xfs_be32(agf + 28), ABTB_MAGIC, &nbno);
        if (error == 0)
                error = alloc_root_children(cnt, xfs_be32(agf + 32), ABTC_MAGIC, &ncnt);
        if (error != 0)
                return error;
        if (s->r->lazy_counts && xfs_be32(agf + 60) != nbno + ncnt)
                return EIO;
        size_t old_bytes = free_leaf_images_size(nbno + ncnt);
        struct free_leaf_images *old = kmem_alloc(old_bytes, KM_NOSLEEP);
        size_t max = (size_t)(nbno == 0 ? 1 : nbno) * ALLOC_LEAF_MAX;
        size_t bytes = (pending + 2 * max) * sizeof(uint64_t);

        if (old == NULL)
                return ENOMEM;
        old->count = nbno + ncnt;
        struct free_leaf_image *bno_leaves = old->leaf, *cnt_leaves = old->leaf + nbno;

        error = read_alloc_children(s, ag, bno, bno_leaves, nbno);
        if (error == 0)
                error = read_alloc_children(s, ag, cnt, cnt_leaves, ncnt);
        if (error != 0)
                goto out;
        ranges = kmem_alloc(bytes, KM_NOSLEEP);
        if (ranges == NULL) {
                error = ENOMEM;
                goto out;
        }
        original = ranges + pending + max;
        if (nbno == 0)
                old_count = read_alloc_records(bno, original);
        for (unsigned i = 0; i < nbno; i++)
                old_count += read_alloc_records(bno_leaves[i].data, original + old_count);
        error = check_old_free_ranges(agf, original, old_count);
        if (error != 0)
                goto out;
        memcpy(ranges, original, old_count * sizeof(*ranges));
        sort_count_ranges(ranges, old_count);
        error = check_count_tree(cnt, cnt_leaves, ncnt, ranges, old_count);
        if (error == 0)
                error = merge_free_ranges(agf, original, old_count, pending_ranges,
                    pending, ranges, &count);
        if (error == 0)
                error = check_free_ranges(s->r, ag, ranges, count, old, NULL);
        if (error != 0)
                goto out;
        uint32_t gain = xfs_be32(agf + 52) - old_free;

        images->agfl_dirty = 0;
        for (;;) {
                if (nbno != 0 && ncnt != 0 &&
                    count > (size_t)ALLOC_NODE_MAX * ALLOC_LEAF_MAX) {
                        grow_roots = 1;
                        goto out;
                }
                error = alloc_leaf_count(count, nbno, &new_bno);
                if (error == 0)
                        error = alloc_leaf_count(count, ncnt, &new_cnt);
                if (error != 0)
                        goto out;
                taken = (new_bno > nbno ? new_bno - nbno : 0) +
                    (new_cnt > ncnt ? new_cnt - ncnt : 0);
                if (taken <= fl_count)
                        break;
                if (taken > ag->slots) {
                        error = ENOSPC;
                        goto out;
                }
                if (!images->agfl_dirty) {
                        memcpy(images->agfl, ag->agfl, sector_size);
                        staged_ag.agfl = images->agfl;
                        images->agfl_dirty = 1;
                }
                unsigned moved = refill_agfl(images->agfl, ag->slots, &last,
                    original, &old_count, taken - fl_count);

                if (moved == 0) {
                        error = ENOSPC;
                        goto out;
                }
                fl_count += moved;
                error = merge_free_ranges(agf, original, old_count, pending_ranges,
                    pending, ranges, &count);
                if (error != 0)
                        goto out;
        }
        unsigned retired = (nbno > new_bno ? nbno - new_bno : 0) +
            (ncnt > new_cnt ? ncnt - new_cnt : 0);

        if (fl_count - taken + retired > ag->slots) {
                error = ENOSPC;
                goto out;
        }
        if (retired != 0 && !images->agfl_dirty) {
                memcpy(images->agfl, ag->agfl, sector_size);
                staged_ag.agfl = images->agfl;
                images->agfl_dirty = 1;
        }
        if (images->agfl_dirty)
                *payload += sector_size + FREE_BUFFER_OVERHEAD;
        error = reserve_free_leaves(s->r, plan, new_bno + new_cnt, retired, payload, out);
        if (error != 0)
                goto out;
        struct free_leaf_image *leaves = (*out)->leaf;

        resize_alloc_leaves(bno, bno_leaves, nbno, leaves, new_bno, &staged_ag, &first,
            ranges, count, 0);
        sort_count_ranges(ranges, count);
        resize_alloc_leaves(cnt, cnt_leaves, ncnt, leaves + new_bno, new_cnt, &staged_ag, &first,
            ranges, count, 1);
        if (retired != 0) {
                struct free_leaf_image *cancels = leaves + new_bno + new_cnt;

                retire_alloc_leaves(images->agfl, ag->slots, &last,
                    bno_leaves, new_bno, nbno, &cancels);
                retire_alloc_leaves(images->agfl, ag->slots, &last,
                    cnt_leaves, new_cnt, ncnt, &cancels);
        }
        if (taken != 0 || images->agfl_dirty) {
                store_be32(agf + 28, new_bno == 0 ? 1 : 2);
                store_be32(agf + 32, new_cnt == 0 ? 1 : 2);
                store_be32(agf + 40, first);
                store_be32(agf + 44, last);
                store_be32(agf + 48, fl_count - taken + retired);
                store_be32(agf + 60, new_bno + new_cnt);
        }
        *freed += gain;
out:
        kmem_free(ranges, bytes);
        kmem_free(old, old_bytes);
        if (grow_roots) {
                /* Restart from the original counters and AGFL before reserving log space. */
                store_be32(agf + 52, old_free);
                store_be32(agf + 56, old_longest);
                return rewrite_deep_alloc(s, ag, images, pending_ranges, pending,
                    plan, freed, payload);
        }
        return error;
}

static void *
grow_alloc_array(void *old, size_t *capacity, size_t needed, size_t width)
{
        size_t count = *capacity;
        void *array;

        if (needed <= count)
                return old;
        count = count == 0 ? 16 : count;
        while (count < needed && count <= SIZE_MAX / 2)
                count *= 2;
        if (count < needed || count > SIZE_MAX / width)
                return NULL;
        array = kmem_alloc(count * width, KM_NOSLEEP);
        if (array == NULL)
                return NULL;
        if (old != NULL) {
                memcpy(array, old, *capacity * width);
                kmem_free(old, *capacity * width);
        }
        *capacity = count;
        return array;
}

static uint64_t
fixed_order_key(uint64_t key, int by_count)
{
        return by_count ? (key << 32) | (key >> 32) : key;
}

static int
fixed_key_equal(uint64_t a, uint64_t b, int by_count)
{
        return by_count ? a == b : (a >> 32) == (b >> 32);
}

/* DFS visits each level in sibling order. The scratch block is per level. */
static int
scan_fixed_alloc(struct buffer_scan *s, const struct alloc_ag *ag,
    struct fixed_alloc_tree *tree, const unsigned char *block, uint32_t agb,
    unsigned level, size_t parent, unsigned slot, uint64_t separator,
    unsigned char *scratch)
{
        unsigned count = xfs_be16(block + 6);
        unsigned max = level == 0 ? ALLOC_LEAF_MAX : ALLOC_NODE_MAX;
        unsigned min = parent == SIZE_MAX ? (level == 0 ? 0 : 2) : max / 2;
        uint32_t magic = tree->by_count ? ABTC_MAGIC : ABTB_MAGIC;
        uint64_t first = fixed_order_key(xfs_be64(block + ALLOC_HEADER), tree->by_count);
        size_t here = tree->nodes_used;

        if (xfs_be32(block) != magic || xfs_be16(block + 4) != level ||
            count < min || count > max || xfs_be32(block + 8) != tree->left[level] ||
            (tree->left[level] != UINT32_MAX && tree->right[level] != agb) ||
            (parent != SIZE_MAX && !fixed_key_equal(separator, first, tree->by_count)))
                return EIO;
        tree->left[level] = agb;
        tree->right[level] = xfs_be32(block + 12);
        struct fixed_alloc_node *nodes = grow_alloc_array(tree->nodes, &tree->nodes_cap,
            here + 1, sizeof(*nodes));

        if (nodes == NULL)
                return ENOMEM;
        tree->nodes = nodes;
        tree->nodes[here] = (struct fixed_alloc_node){
                .key = first, .new_key = first, .boundary = first, .parent = parent, .agb = agb,
                .count = count, .slot = slot, .level = level
        };
        tree->nodes_used++;
        if (level == 0) {
                size_t used = tree->records_used;
                uint64_t *records = grow_alloc_array(tree->records, &tree->records_cap,
                    used + count, sizeof(*records));

                if (count != 0 && records == NULL)
                        return ENOMEM;
                tree->records = records;
                for (unsigned i = 0; i < count; i++)
                        records[used + i] = fixed_order_key(
                            xfs_be64(block + ALLOC_HEADER + i * ALLOC_RECORD), tree->by_count);
                tree->records_used += count;
                tree->leaves++;
                return 0;
        }
        unsigned char *child = scratch + (level - 1) * XFS_BLOCK_SIZE;
        const unsigned fs_basic = XFS_BLOCK_SIZE / XFS_LOG_BASIC;

        for (unsigned i = 0; i < count; i++) {
                uint32_t ptr = xfs_be32(block + ALLOC_PTR_OFFSET + i * 4);
                uint64_t key = fixed_order_key(
                    xfs_be64(block + ALLOC_HEADER + i * ALLOC_RECORD), tree->by_count);

                if (ptr >= s->r->ag_blocks || !valid_intent_extent(s->r, ag->fsb | ptr, 1))
                        return EIO;
                int error = read_afterimage(s, (ag->base + ptr) * fs_basic,
                    XFS_BLOCK_SIZE, child);

                if (error == 0)
                        error = scan_fixed_alloc(s, ag, tree, child, ptr, level - 1,
                            here, i, key, scratch);
                if (error != 0)
                        return error;
        }
        return 0;
}

static int
stage_fixed_node(struct buffer_scan *s, const struct alloc_ag *ag,
    struct xfs_replay_free *plan, size_t *payload, struct fixed_alloc_node *node)
{
        const unsigned fs_basic = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        struct free_leaf_images *image;
        int error;

        if (node->edit != NULL)
                return 0;
        error = reserve_free_leaves(s->r, plan, 1, 0, payload, &image);
        if (error != 0)
                return error;
        image->leaf[0].agb = node->agb;
        node->edit = image->leaf[0].data;
        return read_afterimage(s, (ag->base + node->agb) * fs_basic, XFS_BLOCK_SIZE,
            node->edit);
}

/* A later retirement can obsolete a block staged for an earlier sibling edit. */
static void
discard_fixed_node(struct xfs_replay_free *plan, size_t *payload, struct fixed_alloc_node *node)
{
        if (node->edit == NULL)
                return;
        for (struct free_leaf_images **link = &plan->leaves; *link != NULL; link = &(*link)->next) {
                struct free_leaf_images *image = *link;

                if (image->count == 1 && image->retired == 0 && image->leaf[0].data == node->edit) {
                        *link = image->next;
                        *payload -= XFS_BLOCK_SIZE + FREE_BUFFER_OVERHEAD;
                        kmem_free(image, free_leaf_images_size(1));
                        node->edit = NULL;
                        return;
                }
        }
}

static size_t
fixed_leaf_boundary(const uint64_t *ranges, size_t count, uint64_t key, int by_count)
{
        size_t first = 0, end = count;

        if (!by_count)
                key >>= 32;
        while (first < end) {
                size_t mid = first + (end - first) / 2;
                uint64_t value = by_count ? ranges[mid] : ranges[mid] >> 32;

                if (value < key)
                        first = mid + 1;
                else
                        end = mid;
        }
        return first;
}

static void
store_fixed_key(unsigned char *p, uint64_t ordered, int by_count)
{
        uint64_t disk = fixed_order_key(ordered, by_count);

        store_be32(p, (uint32_t)(disk >> 32));
        store_be32(p + 4, (uint32_t)disk);
}

static size_t
next_fixed_leaf(const struct fixed_alloc_tree *tree, size_t index)
{
        while (++index < tree->nodes_used)
                if (tree->nodes[index].level == 0 && !tree->nodes[index].retired)
                        break;
        return index;
}

/* Insert a child in both the parent block and the preorder walk. */
static void
insert_fixed_child(struct fixed_alloc_tree *tree, size_t at,
    const struct fixed_alloc_node *child)
{
        struct fixed_alloc_node *nodes = tree->nodes, *parent = &nodes[child->parent];
        size_t tail = parent->count - child->slot;
        unsigned char *key = parent->edit + ALLOC_HEADER + child->slot * ALLOC_RECORD;
        unsigned char *ptr = parent->edit + ALLOC_PTR_OFFSET + child->slot * 4;

        memmove(key + ALLOC_RECORD, key, tail * ALLOC_RECORD);
        memmove(ptr + 4, ptr, tail * 4);
        store_fixed_key(key, child->key, tree->by_count);
        store_be32(ptr, child->agb);
        parent->count++;
        store_be32(parent->edit + 4, (parent->level << 16) | parent->count);
        memmove(nodes + at + 1, nodes + at, (tree->nodes_used - at) * sizeof(*nodes));
        tree->nodes_used++;
        for (size_t i = at + 1; i < tree->nodes_used; i++) {
                if (nodes[i].parent == child->parent)
                        nodes[i].slot++;
                else if (nodes[i].parent != SIZE_MAX && nodes[i].parent >= at)
                        nodes[i].parent++;
        }
        nodes[at] = *child;
}

static int
lift_deep_root(struct buffer_scan *s, struct xfs_replay_free *plan,
    size_t *payload, struct fixed_alloc_tree *tree, size_t *leaf_index, uint32_t agb)
{
        struct fixed_alloc_node *nodes = tree->nodes, *root = &nodes[0];
        struct free_leaf_images *image;
        int error = reserve_free_leaves(s->r, plan, 1, 0, payload, &image);

        if (error != 0)
                return error;
        image->leaf[0].agb = agb;
        unsigned char *block = image->leaf[0].data;

        memcpy(block, root->edit, XFS_BLOCK_SIZE);
        memmove(nodes + 2, nodes + 1, (tree->nodes_used - 1) * sizeof(*nodes));
        tree->nodes_used++;
        for (size_t i = 2; i < tree->nodes_used; i++)
                nodes[i].parent = 1;
        nodes[1] = (struct fixed_alloc_node){
                .key = root->key, .new_key = root->key, .boundary = root->key,
                .parent = 0, .edit = block, .agb = agb, .count = root->count, .level = 1
        };
        init_alloc_block(root->edit, xfs_be32(block));
        root->level = 2;
        root->count = 1;
        store_be32(root->edit + 4, (root->level << 16) | root->count);
        store_fixed_key(root->edit + ALLOC_HEADER, root->key, tree->by_count);
        store_be32(root->edit + ALLOC_PTR_OFFSET, agb);
        (*leaf_index)++;
        return 0;
}

static int
split_deep_parent(struct buffer_scan *s, const struct alloc_ag *ag,
    struct xfs_replay_free *plan, size_t *payload, struct fixed_alloc_tree *tree,
    size_t *leaf_index, uint32_t agb)
{
        struct fixed_alloc_node *nodes = tree->nodes;
        size_t index = nodes[*leaf_index].parent;
        struct fixed_alloc_node *left = &nodes[index];
        unsigned keep = left->count / 2, moved = left->count - keep;
        size_t at = index + 1 + keep, sibling = at + moved;
        struct free_leaf_images *image;
        int error = stage_fixed_node(s, ag, plan, payload, left);

        if (error == 0 && sibling < tree->nodes_used)
                error = stage_fixed_node(s, ag, plan, payload, &nodes[sibling]);
        if (error == 0)
                error = reserve_free_leaves(s->r, plan, 1, 0, payload, &image);
        if (error != 0)
                return error;
        image->leaf[0].agb = agb;
        unsigned char *block = image->leaf[0].data;
        unsigned char *keys = left->edit + ALLOC_HEADER + keep * ALLOC_RECORD;
        unsigned char *ptrs = left->edit + ALLOC_PTR_OFFSET + keep * 4;

        init_alloc_block(block, xfs_be32(left->edit));
        store_be32(block + 4, (1u << 16) | moved);
        store_be32(block + 8, left->agb);
        store_be32(block + 12, xfs_be32(left->edit + 12));
        store_be32(left->edit + 12, agb);
        if (sibling < tree->nodes_used)
                store_be32(nodes[sibling].edit + 8, agb);

        memcpy(block + ALLOC_HEADER, keys, moved * ALLOC_RECORD);
        memcpy(block + ALLOC_PTR_OFFSET, ptrs, moved * 4);
        memset(keys, 0, moved * ALLOC_RECORD);
        memset(ptrs, 0, moved * 4);
        left->count = keep;
        store_be32(left->edit + 4, (1u << 16) | keep);

        uint64_t key = nodes[at].key;
        struct fixed_alloc_node right = {
                .key = key, .new_key = key, .boundary = key, .parent = 0,
                .edit = block, .agb = agb, .count = moved, .slot = left->slot + 1, .level = 1
        };

        insert_fixed_child(tree, at, &right);
        for (unsigned i = 0; i < moved; i++) {
                nodes[at + 1 + i].parent = at;
                nodes[at + 1 + i].slot = i;
        }
        if (*leaf_index >= at)
                (*leaf_index)++;
        return 0;
}

struct fixed_alloc_split {
        size_t leaf;
        uint64_t separator;
        unsigned blocks;
};

/* Prefer a spare pointer, then a parent split or an increase in depth. */
static int
find_deep_split(const struct fixed_alloc_tree *tree, const uint64_t *ranges,
    size_t count, struct fixed_alloc_split *out)
{
        size_t left = 0, split = SIZE_MAX, fallback = SIZE_MAX;
        uint64_t separator = 0, fallback_key = 0;

        for (size_t i = next_fixed_leaf(tree, 0); i < tree->nodes_used;
            i = next_fixed_leaf(tree, i)) {
                const struct fixed_alloc_node *leaf = &tree->nodes[i];
                size_t following = next_fixed_leaf(tree, i);
                size_t right = following == tree->nodes_used ? count :
                    fixed_leaf_boundary(ranges, count, tree->nodes[following].key, tree->by_count);

                if (right - left > ALLOC_LEAF_MAX && leaf->parent != SIZE_MAX) {
                        const struct fixed_alloc_node *parent = &tree->nodes[leaf->parent];
                        uint64_t middle = ranges[left + (right - left) / 2];

                        if (parent->count < ALLOC_NODE_MAX) {
                                split = i;
                                separator = middle;
                                break;
                        }
                        if (fallback == SIZE_MAX &&
                            ((parent->parent == 0 && tree->nodes[0].count < ALLOC_NODE_MAX) ||
                             (parent->parent == SIZE_MAX && parent->level == 1))) {
                                fallback = i;
                                fallback_key = middle;
                        }
                }
                left = right;
        }
        if (split != SIZE_MAX) {
                *out = (struct fixed_alloc_split){ split, separator, 1 };
        } else if (fallback != SIZE_MAX) {
                unsigned blocks = tree->nodes[fallback].parent == 0 ? 3 : 2;

                *out = (struct fixed_alloc_split){ fallback, fallback_key, blocks };
        } else {
                return EOPNOTSUPP;
        }
        return 0;
}

static int
grow_deep_leaf(struct buffer_scan *s, const struct alloc_ag *ag,
    struct xfs_replay_free *plan, size_t *payload, struct fixed_alloc_tree *tree,
    const struct fixed_alloc_split *growth, unsigned *first)
{
        size_t split = growth->leaf;
        uint64_t separator = growth->separator;
        unsigned needed = growth->blocks;
        int error;
        struct fixed_alloc_node *nodes = grow_alloc_array(tree->nodes, &tree->nodes_cap,
            tree->nodes_used + needed, sizeof(*nodes));

        if (nodes == NULL)
                return ENOMEM;
        tree->nodes = nodes;
        if (needed == 3) {
                uint32_t agb = xfs_be32(ag->agfl + *first * 4);

                error = lift_deep_root(s, plan, payload, tree, &split, agb);
                if (error != 0)
                        return error;
                *first = (*first + 1) % ag->slots;
        }
        if (needed > 1) {
                uint32_t agb = xfs_be32(ag->agfl + *first * 4);

                error = split_deep_parent(s, ag, plan, payload, tree, &split, agb);
                if (error != 0)
                        return error;
                *first = (*first + 1) % ag->slots;
        }
        size_t following = next_fixed_leaf(tree, split);
        struct fixed_alloc_node *leaf = &nodes[split], *parent = &nodes[leaf->parent];

        error = stage_fixed_node(s, ag, plan, payload, parent);
        if (error == 0)
                error = stage_fixed_node(s, ag, plan, payload, leaf);
        if (error != 0)
                return error;
        uint32_t agb = xfs_be32(ag->agfl + *first * 4);
        uint32_t sibling = xfs_be32(leaf->edit + 12);

        if (following < tree->nodes_used) {
                error = stage_fixed_node(s, ag, plan, payload, &nodes[following]);
                if (error != 0)
                        return error;
                store_be32(nodes[following].edit + 8, agb);
        }
        struct free_leaf_images *image;

        error = reserve_free_leaves(s->r, plan, 1, 0, payload, &image);
        if (error != 0)
                return error;
        image->leaf[0].agb = agb;
        unsigned char *block = image->leaf[0].data;

        init_alloc_block(block, xfs_be32(leaf->edit));
        store_be32(block + 8, leaf->agb);
        store_be32(block + 12, sibling);
        store_be32(leaf->edit + 12, agb);
        struct fixed_alloc_node child = {
                .key = separator, .new_key = separator, .boundary = separator,
                .parent = leaf->parent, .edit = block, .agb = agb, .slot = leaf->slot + 1
        };

        insert_fixed_child(tree, split + 1, &child);
        tree->leaves++;
        *first = (*first + 1) % ag->slots;
        return 0;
}

static int
fixed_parent_can_lose(const struct fixed_alloc_tree *tree, size_t leaf)
{
        size_t p = tree->nodes[leaf].parent;

        return p != SIZE_MAX && tree->nodes[p].count > (p == 0 ? 2 : ALLOC_NODE_MAX / 2);
}

/* Find a pair of adjacent parents that fit after the leaf is removed. */
static size_t
fixed_parent_merge(const struct fixed_alloc_tree *tree, size_t leaf, size_t *right)
{
        size_t parent = tree->nodes[leaf].parent;
        size_t previous = SIZE_MAX;

        if (parent == SIZE_MAX || tree->nodes[parent].parent != 0)
                return SIZE_MAX;
        for (size_t i = 1; i < tree->nodes_used; i++) {
                const struct fixed_alloc_node *node = &tree->nodes[i];

                if (node->retired || node->parent != 0)
                        continue;
                if (i == parent && previous != SIZE_MAX &&
                    tree->nodes[previous].count + node->count - 1 <= ALLOC_NODE_MAX) {
                        *right = parent;
                        return previous;
                }
                if (previous == parent) {
                        if (tree->nodes[parent].count + node->count - 1 <= ALLOC_NODE_MAX) {
                                *right = i;
                                return parent;
                        }
                        break;
                }
                previous = i;
        }
        return SIZE_MAX;
}

static void
remove_fixed_child(struct fixed_alloc_tree *tree, size_t child)
{
        struct fixed_alloc_node *node = &tree->nodes[child];
        struct fixed_alloc_node *parent = &tree->nodes[node->parent];
        unsigned slot = node->slot;
        size_t tail = parent->count - slot - 1;
        unsigned char *key = parent->edit + ALLOC_HEADER + slot * ALLOC_RECORD;
        unsigned char *ptr = parent->edit + ALLOC_PTR_OFFSET + slot * 4;

        memmove(key, key + ALLOC_RECORD, tail * ALLOC_RECORD);
        memmove(ptr, ptr + 4, tail * 4);
        memset(key + tail * ALLOC_RECORD, 0, ALLOC_RECORD);
        store_be32(ptr + tail * 4, 0);
        parent->count--;
        store_be32(parent->edit + 4, (parent->level << 16) | parent->count);
        if (slot == 0)
                parent->new_key = fixed_order_key(xfs_be64(key), tree->by_count);
        for (size_t i = child + 1; i < tree->nodes_used; i++)
                if (!tree->nodes[i].retired && tree->nodes[i].parent == node->parent)
                        tree->nodes[i].slot--;
        node->retired = 1;
}

static int
merge_fixed_parents(struct buffer_scan *s, const struct alloc_ag *ag,
    struct xfs_replay_free *plan, size_t *payload, struct fixed_alloc_tree *tree,
    size_t left, size_t right)
{
        struct fixed_alloc_node *root = &tree->nodes[0];
        int collapse = root->count == 2;
        size_t destination = collapse ? 0 : left;
        struct fixed_alloc_node *parent = &tree->nodes[destination];
        int error = stage_fixed_node(s, ag, plan, payload, parent);

        if (error != 0)
                return error;
        uint32_t next_agb = UINT32_MAX;
        unsigned used = 0;

        /* Keep the AGF root block and replace its pointers with the leaf pointers. */
        if (collapse)
                memset(parent->edit + ALLOC_HEADER, 0, XFS_BLOCK_SIZE - ALLOC_HEADER);
        for (size_t i = left + 1; i < tree->nodes_used; i++) {
                struct fixed_alloc_node *node = &tree->nodes[i];

                if (node->retired)
                        continue;
                if (i > right && node->parent == 0) {
                        error = stage_fixed_node(s, ag, plan, payload, node);
                        if (error != 0)
                                return error;
                        store_be32(node->edit + 8, parent->agb);
                        next_agb = node->agb;
                        break;
                }
                if (node->parent != left && node->parent != right)
                        continue;
                if (used == 0)
                        parent->new_key = node->new_key;
                store_fixed_key(parent->edit + ALLOC_HEADER + used * ALLOC_RECORD,
                    node->new_key, tree->by_count);
                store_be32(parent->edit + ALLOC_PTR_OFFSET + used * 4, node->agb);
                node->parent = destination;
                node->slot = used++;
        }
        parent->level = 1;
        parent->count = used;
        store_be32(parent->edit + 4, (parent->level << 16) | used);
        store_be32(parent->edit + 12, next_agb);
        if (collapse) {
                tree->nodes[left].retired = 1;
                tree->nodes[right].retired = 1;
        } else {
                remove_fixed_child(tree, right);
        }
        return 0;
}

static int
retire_deep_leaf(struct buffer_scan *s, const struct alloc_ag *ag,
    struct xfs_replay_free *plan, size_t *payload, struct fixed_alloc_tree *tree,
    const uint64_t *ranges, size_t count, unsigned available,
    struct free_leaf_images **retired)
{
        size_t start = 0, previous = SIZE_MAX, chosen = SIZE_MAX;
        size_t left = next_fixed_leaf(tree, 0);
        size_t fallback = SIZE_MAX, fallback_previous = SIZE_MAX;
        size_t merge_left = SIZE_MAX, merge_right = SIZE_MAX;
        int transfer = 0, fallback_transfer = 0;

        /* A pair with too few records can share one leaf without spilling. */
        while (left < tree->nodes_used) {
                size_t right = next_fixed_leaf(tree, left);

                if (right == tree->nodes_used)
                        break;
                size_t after = next_fixed_leaf(tree, right);
                size_t middle = fixed_leaf_boundary(ranges, count, tree->nodes[right].boundary,
                    tree->by_count);
                size_t end = after == tree->nodes_used ? count :
                    fixed_leaf_boundary(ranges, count, tree->nodes[after].boundary, tree->by_count);

                if (end - start <= ALLOC_LEAF_MAX &&
                    (middle - start < ALLOC_LEAF_MIN || end - middle < ALLOC_LEAF_MIN)) {
                        if (fixed_parent_can_lose(tree, right)) {
                                chosen = right;
                                previous = left;
                                break;
                        }
                        if (fixed_parent_can_lose(tree, left)) {
                                chosen = left;
                                transfer = 1;
                                break;
                        }
                        if (fallback == SIZE_MAX) {
                                merge_left = fixed_parent_merge(tree, right, &merge_right);
                                if (merge_left != SIZE_MAX) {
                                        fallback = right;
                                        fallback_previous = left;
                                } else {
                                        merge_left = fixed_parent_merge(tree, left, &merge_right);
                                        if (merge_left != SIZE_MAX) {
                                                fallback = left;
                                                fallback_previous = previous;
                                                fallback_transfer = 1;
                                        }
                                }
                        }
                }
                previous = left;
                left = right;
                start = middle;
        }
        unsigned blocks = 1;
        if (chosen == SIZE_MAX) {
                if (fallback == SIZE_MAX)
                        return EOPNOTSUPP;
                chosen = fallback;
                previous = fallback_previous;
                transfer = fallback_transfer;
                blocks = tree->nodes[0].count == 2 ? 3 : 2;
        }
        if (available < blocks)
                return ENOSPC;
        struct fixed_alloc_node *leaf = &tree->nodes[chosen];

        discard_fixed_node(plan, payload, leaf);
        if (blocks > 1)
                discard_fixed_node(plan, payload, &tree->nodes[merge_right]);
        if (blocks == 3)
                discard_fixed_node(plan, payload, &tree->nodes[merge_left]);
        int error = reserve_free_leaves(s->r, plan, 0, blocks, payload, retired);

        if (error != 0)
                return error;
        size_t following = next_fixed_leaf(tree, chosen);

        (*retired)->leaf[0].agb = leaf->agb;
        if (transfer)
                tree->nodes[following].boundary = leaf->boundary;
        if (blocks > 1) {
                (*retired)->leaf[blocks - 1].agb = tree->nodes[merge_right].agb;
                if (blocks == 3)
                        (*retired)->leaf[1].agb = tree->nodes[merge_left].agb;
                leaf->retired = 1;
                error = merge_fixed_parents(s, ag, plan, payload, tree, merge_left, merge_right);
        } else {
                error = stage_fixed_node(s, ag, plan, payload, &tree->nodes[leaf->parent]);
                if (error == 0)
                        remove_fixed_child(tree, chosen);
        }
        if (error != 0)
                return error;
        uint32_t left_agb = previous == SIZE_MAX ? UINT32_MAX : tree->nodes[previous].agb;
        uint32_t right_agb = following == tree->nodes_used ? UINT32_MAX : tree->nodes[following].agb;

        if (previous != SIZE_MAX) {
                error = stage_fixed_node(s, ag, plan, payload, &tree->nodes[previous]);
                if (error != 0)
                        return error;
                store_be32(tree->nodes[previous].edit + 12, right_agb);
        }
        if (following < tree->nodes_used) {
                error = stage_fixed_node(s, ag, plan, payload, &tree->nodes[following]);
                if (error != 0)
                        return error;
                store_be32(tree->nodes[following].edit + 8, left_agb);
        }
        tree->leaves--;
        return 0;
}

/* Preserve the old separators where both sides can satisfy occupancy. */
static int
rewrite_fixed_leaves(struct buffer_scan *s, const struct alloc_ag *ag,
    struct xfs_replay_free *plan, size_t *payload, struct fixed_alloc_tree *tree,
    const uint64_t *ranges, size_t count)
{
        const size_t min = tree->leaves == 1 ? 0 : ALLOC_LEAF_MIN;
        size_t used = 0, old_used = 0, remaining = tree->leaves;

        if (count < min * remaining || count > ALLOC_LEAF_MAX * remaining)
                return EOPNOTSUPP;
        for (size_t i = 0; i < tree->nodes_used; i++) {
                struct fixed_alloc_node *node = &tree->nodes[i];

                if (node->level != 0)
                        continue;
                if (node->retired) {
                        old_used += node->count;
                        continue;
                }
                size_t next = next_fixed_leaf(tree, i);

                size_t boundary = count;

                remaining--;
                if (remaining != 0)
                        boundary = fixed_leaf_boundary(ranges, count, tree->nodes[next].boundary,
                            tree->by_count);
                size_t low = used + min, high = used + ALLOC_LEAF_MAX;

                if (count > remaining * ALLOC_LEAF_MAX &&
                    low < count - remaining * ALLOC_LEAF_MAX)
                        low = count - remaining * ALLOC_LEAF_MAX;
                if (high > count - remaining * min)
                        high = count - remaining * min;
                if (boundary < low)
                        boundary = low;
                if (boundary > high)
                        boundary = high;
                size_t nr = boundary - used;
                const uint64_t *slice = ranges + used;

                if (nr != node->count || (nr != 0 && memcmp(slice, tree->records + old_used,
                    nr * sizeof(*slice)) != 0)) {
                        int error = stage_fixed_node(s, ag, plan, payload, node);

                        if (error != 0)
                                return error;
                        write_alloc_records(node->edit, slice, nr, tree->by_count);
                        if (nr != 0)
                                node->new_key = slice[0];
                }
                old_used += node->count;
                used = boundary;
        }
        for (size_t i = tree->nodes_used; i > 1; i--) {
                const struct fixed_alloc_node *node = &tree->nodes[i - 1];

                if (node->retired || fixed_key_equal(node->key, node->new_key, tree->by_count))
                        continue;
                struct fixed_alloc_node *parent = &tree->nodes[node->parent];
                int error = stage_fixed_node(s, ag, plan, payload, parent);

                if (error != 0)
                        return error;
                unsigned char *key = parent->edit + ALLOC_HEADER + node->slot * ALLOC_RECORD;
                store_fixed_key(key, node->new_key, tree->by_count);
                if (node->slot == 0)
                        parent->new_key = node->new_key;
        }
        return 0;
}

static int
stage_deep_agfl(const struct xfs_recovery *r, const struct alloc_ag *ag,
    struct free_ag_images *images, size_t *payload)
{
        unsigned size = ag->slots * 4;

        if (images->agfl_dirty)
                return 0;
        *payload += size + FREE_BUFFER_OVERHEAD;
        if (*payload > r->record_size)
                return ENOSPC;
        memcpy(images->agfl, ag->agfl, size);
        images->agfl_dirty = 1;
        return 0;
}

struct deep_alloc_reserve {
        uint64_t *records;
        size_t record_count, bytes;
        unsigned first, last, blocks;
};

static int
refill_deep_agfl(const struct xfs_recovery *r, const struct alloc_ag *ag,
    struct free_ag_images *images, size_t *payload, struct deep_alloc_reserve *reserve,
    const uint64_t *original, unsigned needed)
{
        int error = stage_deep_agfl(r, ag, images, payload);

        if (error != 0)
                return error;
        if (reserve->records == NULL) {
                reserve->bytes = reserve->record_count * sizeof(*reserve->records);
                reserve->records = kmem_alloc(reserve->bytes, KM_NOSLEEP);
                if (reserve->records == NULL)
                        return ENOMEM;
                memcpy(reserve->records, original, reserve->bytes);
        }
        unsigned moved = refill_agfl(images->agfl, ag->slots, &reserve->last,
            reserve->records, &reserve->record_count, needed);

        if (moved == 0)
                return ENOSPC;
        reserve->blocks += moved;
        return 0;
}

static int
rewrite_deep_alloc(struct buffer_scan *s, const struct alloc_ag *ag,
    struct free_ag_images *images, const uint64_t *pending, size_t pending_count,
    struct xfs_replay_free *plan, uint64_t *freed, size_t *payload)
{
        struct fixed_alloc_tree trees[2] = { { 0 }, { .by_count = 1 } };
        unsigned char *agf = images->data[0];
        size_t scratch_bytes = (ALLOC_FIXED_DEPTH - 1) * XFS_BLOCK_SIZE, bytes = 0;
        unsigned char *scratch = kmem_alloc(scratch_bytes, KM_NOSLEEP);
        uint64_t *ranges = NULL;
        uint32_t old_free = xfs_be32(agf + 52);
        size_t count;
        struct deep_alloc_reserve reserve = {
                .first = xfs_be32(agf + 40), .last = xfs_be32(agf + 44),
                .blocks = xfs_be32(agf + 48)
        };
        int error = ENOMEM;

        images->agfl_dirty = 0;
        if (scratch == NULL)
                return error;
        for (unsigned i = 0; i < 2; i++) {
                unsigned depth = xfs_be32(agf + 28 + i * 4);
                uint32_t agb = xfs_be32(agf + 16 + i * 4);
                unsigned char *root = images->data[i + 1];

                for (unsigned l = 0; l < depth; l++)
                        trees[i].left[l] = trees[i].right[l] = UINT32_MAX;
                error = scan_fixed_alloc(s, ag, &trees[i], root, agb, depth - 1,
                    SIZE_MAX, 0, 0, scratch);
                if (error != 0)
                        goto out;
                for (unsigned l = 0; l < depth; l++)
                        if (trees[i].right[l] != UINT32_MAX) {
                                error = EIO;
                                goto out;
                        }
                trees[i].nodes[0].edit = root;
        }
        size_t old_count = trees[0].records_used;

        reserve.record_count = old_count;

        if (old_count != trees[1].records_used || (s->r->lazy_counts &&
            xfs_be32(agf + 60) != trees[0].nodes_used + trees[1].nodes_used - 2)) {
                error = EIO;
                goto out;
        }
        error = check_old_free_ranges(agf, trees[0].records, old_count);
        if (error != 0)
                goto out;
        bytes = (old_count + pending_count) * sizeof(*ranges);
        ranges = kmem_alloc(bytes, KM_NOSLEEP);
        if (ranges == NULL) {
                error = ENOMEM;
                goto out;
        }
        if (old_count != 0) {
                memcpy(ranges, trees[0].records, old_count * sizeof(*ranges));
                sort_count_ranges(ranges, old_count);
                if (memcmp(ranges, trees[1].records, old_count * sizeof(*ranges)) != 0) {
                        error = EIO;
                        goto out;
                }
        }
        error = merge_free_ranges(agf, trees[0].records, old_count, pending, pending_count,
            ranges, &count);
        if (error == 0)
                error = check_free_ranges(s->r, ag, ranges, count, NULL, trees);
        if (error != 0)
                goto out;

        const uint32_t gain = xfs_be32(agf + 52) - old_free;
        unsigned add[2], taken = 0;
        size_t old_blocks = trees[0].nodes_used + trees[1].nodes_used - 2;

        for (;;) {
                unsigned max_needed = 0;

                for (unsigned i = 0; i < 2; i++) {
                        size_t capacity = trees[i].leaves * ALLOC_LEAF_MAX;

                        if (count > capacity && trees[i].nodes[0].level == 0) {
                                error = EOPNOTSUPP;
                                goto out;
                        }
                        add[i] = count > capacity ?
                            (count - capacity + ALLOC_LEAF_MAX - 1) / ALLOC_LEAF_MAX : 0;
                        if (add[i] != 0) {
                                const struct fixed_alloc_node *root = &trees[i].nodes[0];

                                max_needed += 2 * add[i];
                                if (root->level == 1 && root->count + add[i] > ALLOC_NODE_MAX)
                                        max_needed++;
                        }
                }
                if (max_needed <= reserve.blocks)
                        break;

                /* Count new leaves, root promotions and immediate parent splits. */
                unsigned needed = 0;

                for (unsigned i = 0; i < 2; i++) {
                        if (!add[i])
                                continue;
                        if (i != 0)
                                sort_count_ranges(ranges, count);
                        struct fixed_alloc_split growth;

                        error = find_deep_split(&trees[i], ranges, count, &growth);
                        if (error != 0)
                                goto out;
                        const struct fixed_alloc_node *root = &trees[i].nodes[0];

                        needed += add[i];
                        if (root->level == 1 && root->count + add[i] > ALLOC_NODE_MAX)
                                needed += 2;
                        else
                                needed += growth.blocks - 1;
                }
                if (needed > ag->slots) {
                        error = ENOSPC;
                        goto out;
                }
                int replenish = needed > reserve.blocks;

                if (replenish) {
                        error = refill_deep_agfl(s->r, ag, images, payload, &reserve,
                            trees[0].records, needed - reserve.blocks);
                        if (error != 0)
                                goto out;
                }
                if (add[1] || replenish) {
                        /* Restore BNO order and recalculate occupancy after a refill. */
                        const uint64_t *original = reserve.records != NULL ?
                            reserve.records : trees[0].records;

                        error = merge_free_ranges(agf, original, reserve.record_count,
                            pending, pending_count, ranges, &count);
                        if (error != 0)
                                goto out;
                }
                if (!replenish)
                        break;
        }
        if (add[0] != 0 || add[1] != 0) {
                struct alloc_ag staged_ag = *ag;

                /* Finish growing both indexes before assigning records to either. */
                for (unsigned i = 0; i < 2;) {
                        if (count <= trees[i].leaves * ALLOC_LEAF_MAX) {
                                if (++i == 1)
                                        sort_count_ranges(ranges, count);
                                continue;
                        }
                        struct fixed_alloc_split growth;

                        error = find_deep_split(&trees[i], ranges, count, &growth);
                        if (error != 0)
                                goto out;
                        if (growth.blocks > reserve.blocks) {
                                error = refill_deep_agfl(s->r, ag, images, payload, &reserve,
                                    trees[0].records, growth.blocks - reserve.blocks);
                                if (error != 0)
                                        goto out;
                                error = merge_free_ranges(agf, reserve.records, reserve.record_count,
                                    pending, pending_count, ranges, &count);
                                if (error != 0)
                                        goto out;
                                /* A changed record count can affect either index. */
                                i = 0;
                                continue;
                        }
                        if (images->agfl_dirty)
                                staged_ag.agfl = images->agfl;
                        error = grow_deep_leaf(s, &staged_ag, plan, payload, &trees[i],
                            &growth, &reserve.first);
                        if (error != 0)
                                goto out;
                        reserve.blocks -= growth.blocks;
                        taken += growth.blocks;
                }
                const uint64_t *original = reserve.records != NULL ? reserve.records : trees[0].records;

                error = merge_free_ranges(agf, original, reserve.record_count,
                    pending, pending_count, ranges, &count);
                if (error != 0)
                        goto out;
        }
        unsigned returned = 0;

        for (unsigned i = 0; i < 2; i++) {
                if (i != 0)
                        sort_count_ranges(ranges, count);
                size_t minimum = trees[i].leaves == 1 ? 0 : trees[i].leaves * ALLOC_LEAF_MIN;

                if (count < minimum) {
                        if (count < 2 * ALLOC_LEAF_MIN) {
                                error = EOPNOTSUPP;
                                goto out;
                        }
                        error = stage_deep_agfl(s->r, ag, images, payload);
                        if (error != 0)
                                goto out;
                        size_t drop = (minimum - count + ALLOC_LEAF_MIN - 1) / ALLOC_LEAF_MIN;

                        for (size_t j = 0; j < drop; j++) {
                                struct free_leaf_images *retired;
                                unsigned available = ag->slots - (reserve.blocks + returned);

                                error = retire_deep_leaf(s, ag, plan, payload, &trees[i],
                                    ranges, count, available, &retired);
                                if (error != 0)
                                        goto out;
                                for (unsigned k = 0; k < retired->count; k++)
                                        append_agfl_block(images->agfl, ag->slots, &reserve.last,
                                            retired->leaf[k].agb);
                                returned += retired->count;
                        }
                }
                store_be32(agf + 28 + i * 4, trees[i].nodes[0].level + 1);
                error = rewrite_fixed_leaves(s, ag, plan, payload, &trees[i], ranges, count);
                if (error != 0)
                        goto out;
        }
        if (taken != 0 || images->agfl_dirty) {
                store_be32(agf + 40, reserve.first);
                store_be32(agf + 44, reserve.last);
                store_be32(agf + 48, reserve.blocks + returned);
                store_be32(agf + 60, (uint32_t)(old_blocks + taken - returned));
        }
        *freed += gain;
out:
        kmem_free(reserve.records, reserve.bytes);
        kmem_free(ranges, bytes);
        kmem_free(scratch, scratch_bytes);
        for (unsigned i = 0; i < 2; i++) {
                kmem_free(trees[i].nodes, trees[i].nodes_cap * sizeof(*trees[i].nodes));
                kmem_free(trees[i].records, trees[i].records_cap * sizeof(*trees[i].records));
        }
        return error;
}

static int
encode_free_buffer(struct xfs_log_vector *vectors, unsigned char *format,
    const unsigned char *data, uint64_t block, unsigned size, unsigned type)
{
        int bytes = xfs_log_encode_full_buffer(format, FREE_FORMAT_SIZE, block,
            size / XFS_LOG_BASIC, type);

        if (bytes < 0)
                return EIO;
        vectors[0] = (struct xfs_log_vector){ format, bytes };
        vectors[1] = (struct xfs_log_vector){ data, size };
        return 0;
}

static int prepare_free_batch(struct buffer_scan *, struct xfs_replay_free **, int);

static int
prepare_orphan_intent(struct xfs_recovery *r, struct buffer_scan *s,
    struct xfs_replay_orphans *plan, size_t index)
{
        size_t bytes = 16 + plan->extent_count * 16;

        if (plan->payload + bytes + XFS_LOG_OP_SIZE > r->record_size)
                return ENOSPC;
        for (size_t i = 0; i < plan->extent_count; i++) {
                uint64_t start = orphan_basic_block(r, plan->extents[i].fsb);
                uint64_t end = start + (uint64_t)plan->extents[i].blocks * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);

                for (const struct orphan_afterimage *image = plan->images; image != NULL; image = image->next)
                        if (!image->cancelled && image->block < end &&
                            start < image->block + image->size / XFS_LOG_BASIC)
                                return EIO;
        }
        struct xfs_log_region *intent = kmem_alloc(sizeof(*intent) + bytes, KM_NOSLEEP);

        if (intent == NULL)
                return ENOMEM;
        plan->intent = intent;
        intent->next = NULL;
        intent->capacity = intent->length = bytes;
        /* An interrupted append has the same last committed LSN on restart. */
        int encoded = xfs_log_encode_efi(intent->bytes, bytes, r->last_lsn,
            plan->extents, (uint32_t)plan->extent_count);

        if (encoded < 0)
                return EIO;
        plan->vectors[index] = (struct xfs_log_vector){ intent->bytes, bytes };

        /* Check the eventual free against the replayed allocator before committing it. */
        struct xfs_replay_free *completion = NULL;
        int pending_orphans = 0;

        s->keep_extents = 1;
        int error = match_intent(s, intent, XFS_LI_EFI);

        if (error == 0) {
                /* The old tree still owns the extents being retired by this checkpoint. */
                s->orphan_preflight = plan;
                error = finish_scan(s, 1, NULL, &pending_orphans);
                s->orphan_preflight = NULL;
        }
        if (error == 0 && plan->retired_count != plan->released_chunks) {
                /* The allocator must protect the root that survives the orphan checkpoint. */
                for (const struct orphan_afterimage *image = plan->images;
                    image != NULL && error == 0; image = image->next) {
                        if (image->type == XFS_BLFT_AGI && !image->cancelled)
                                error = stage_bytes(s, image->block, 0, image->data, image->size);
                }
        }
        if (error == 0)
                error = prepare_free_batch(s, &completion, 1);
        if (error == 0)
                error = xfs_recovery_check_followup(r, plan->vectors, index + 1,
                    completion->vectors, completion->count);
        xfs_recovery_free_extent_plan(completion);
        return error;
}

int
xfs_recovery_prepare_orphans(struct xfs_recovery *r, struct xfs_replay_orphans **out,
    const struct xfs_log_vector **vectors, size_t *count)
{
        *out = NULL;
        *vectors = NULL;
        *count = 0;
        r->walked = 0;

        struct xfs_replay_orphans *plan = kmem_zalloc(sizeof(*plan), KM_NOSLEEP);

        if (plan == NULL)
                return ENOMEM;
        struct buffer_scan *s = kmem_zalloc(sizeof(*s), KM_NOSLEEP);
        int error = ENOMEM;

        if (s == NULL)
                goto fail;
        plan->payload = XFS_LOG_CHECKPOINT_OVERHEAD;
        error = scan_replay(r, s, 0, plan);
        if (error == 0 && plan->retired_count != 0) {
                s->checkpoint = 0;
                s->retire_cancel_plan = plan;
                error = xfs_recovery_walk(r, stage_checkpoint, s);
                s->retire_cancel_plan = NULL;
        }
        if (error == 0) {
                size_t nvec = plan->buffer_vectors + (plan->extent_count != 0);

                plan->vectors = kmem_alloc(nvec * sizeof(*plan->vectors), KM_NOSLEEP);
                if (plan->vectors == NULL)
                        error = ENOMEM;
        }
        size_t i = 0;

        for (struct orphan_afterimage *image = plan->images; error == 0 && image != NULL;
            image = image->next) {
                if (image->cancelled) {
                        int bytes = xfs_log_encode_cancel_buffer(image->format, sizeof(image->format),
                            image->block, image->size / XFS_LOG_BASIC);

                        if (bytes < 0)
                                error = EIO;
                        else
                                plan->vectors[i++] = (struct xfs_log_vector){ image->format, bytes };
                } else {
                        error = encode_free_buffer(plan->vectors + i, image->format, image->data,
                            image->block, image->size, image->type);
                        i += 2;
                }
        }
        if (error == 0 && plan->extent_count != 0) {
                error = prepare_orphan_intent(r, s, plan, i);
                i++;
        }
        free_scan(s, NULL);
        if (error != 0)
                goto fail;
        /* This plan was rebuilt from the active log, including any extent checkpoint. */
        r->needs_staging = 0;
        *out = plan;
        *vectors = plan->vectors;
        *count = i;
        return 0;

fail:
        r->walked = 0;
        xfs_recovery_free_orphan_plan(plan);
        return error;
}

void
xfs_recovery_free_orphan_plan(struct xfs_replay_orphans *plan)
{
        if (plan == NULL)
                return;
        while (plan->images != NULL) {
                struct orphan_afterimage *image = plan->images;

                plan->images = image->next;
                kmem_free(image, sizeof(*image) + (image->cancelled ? 0 : image->size));
        }
        size_t nvec = plan->buffer_vectors + (plan->extent_count != 0);

        if (plan->intent != NULL)
                kmem_free(plan->intent, sizeof(*plan->intent) + plan->intent->capacity);
        kmem_free(plan->extents, plan->extent_capacity * sizeof(*plan->extents));
        kmem_free(plan->retired, plan->retired_capacity * sizeof(*plan->retired));
        kmem_free(plan->vectors, nvec * sizeof(*plan->vectors));
        kmem_free(plan, sizeof(*plan));
}

static int
prepare_group_free(struct buffer_scan *s, uint64_t ag, const uint64_t *ranges,
    size_t pending, struct free_ag_images *images, struct xfs_replay_free *plan,
    uint64_t *freed, size_t *payload)
{
        const struct xfs_recovery *r = s->r;
        const unsigned ss = r->log_sector_step * r->dev->bd_secsize;
        const unsigned ss_basic = ss / XFS_LOG_BASIC;
        const unsigned fs_basic = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        const uint64_t fs_blocks = volume_basic_blocks(r) / fs_basic;
        uint64_t ag_fsb = ag << r->ag_shift;
        uint64_t base = ag * r->ag_blocks;
        uint64_t remaining = fs_blocks - base;
        uint64_t blocks[] = { base * fs_basic + ss_basic, 0, 0 };
        const unsigned sizes[] = { ss, XFS_BLOCK_SIZE, XFS_BLOCK_SIZE };
        const unsigned types[] = { XFS_BLFT_AGF, XFS_BLFT_BTREE, XFS_BLFT_BTREE };
        const unsigned slots = ss / 4;
        unsigned char *agf = images->data[0];
        unsigned char *agi, *agfl;
        struct free_leaf_images *previous = plan->leaves, *leaves = NULL;
        int error;

        error = read_afterimage(s, blocks[0], ss, agf);
        if (error != 0)
                return error;
        if (xfs_be32(agf) != AGF_MAGIC || xfs_be32(agf + 4) != 1 ||
            xfs_be32(agf + 8) != ag ||
            xfs_be32(agf + 12) != (remaining < r->ag_blocks ? remaining : r->ag_blocks))
                return EIO;
        unsigned bno_depth = xfs_be32(agf + 28), cnt_depth = xfs_be32(agf + 32);

        if (bno_depth < 1 || bno_depth > ALLOC_FIXED_DEPTH || cnt_depth < 1 ||
            cnt_depth > ALLOC_FIXED_DEPTH)
                return EOPNOTSUPP;

        unsigned first = xfs_be32(agf + 40), last = xfs_be32(agf + 44);
        unsigned fl_count = xfs_be32(agf + 48);

        if (first >= slots || last >= slots || fl_count > slots ||
            (first + fl_count + slots - 1) % slots != last ||
            !valid_destination(r, base * fs_basic + 3 * ss_basic, ss_basic))
                return EIO;
        error = get_sector(s, base * fs_basic + 2 * ss_basic, 0, &agi);
        if (error == 0)
                error = get_sector(s, base * fs_basic + 3 * ss_basic, 0, &agfl);
        if (error != 0)
                return error;
        for (unsigned i = 1; i < FREE_AG_BUFFERS; i++) {
                uint32_t agb = xfs_be32(agf + 16 + (i - 1) * 4);

                if (agb >= r->ag_blocks || !valid_intent_extent(r, ag_fsb | agb, 1))
                        return EIO;
                blocks[i] = (base + agb) * fs_basic;
                error = read_afterimage(s, blocks[i], sizes[i], images->data[i]);
                if (error != 0)
                        return error;
        }
        const struct alloc_ag geometry = { ag_fsb, base, agf, agfl, slots, xfs_be32(agi + 20) };

        if (bno_depth == ALLOC_FIXED_DEPTH || cnt_depth == ALLOC_FIXED_DEPTH) {
                error = rewrite_deep_alloc(s, &geometry, images, ranges, pending,
                    plan, freed, payload);
        } else {
                error = rewrite_alloc_trees(s, &geometry, images, ranges, pending,
                    plan, freed, payload, &leaves);
        }
        if (error != 0)
                return error;
        for (unsigned i = 0; i < FREE_AG_BUFFERS; i++) {
                error = encode_free_buffer(plan->vectors + plan->count, images->format[i],
                    images->data[i], blocks[i], sizes[i], types[i]);
                if (error != 0)
                        return error;
                plan->count += 2;
        }
        for (leaves = plan->leaves; leaves != previous; leaves = leaves->next) {
                unsigned live = leaves->count - leaves->retired;

                for (unsigned i = 0; i < live; i++) {
                        struct free_leaf_image *leaf = &leaves->leaf[i];

                        error = encode_free_buffer(plan->vectors + plan->count, leaf->format,
                            leaf->data, (base + leaf->agb) * fs_basic, XFS_BLOCK_SIZE, XFS_BLFT_BTREE);
                        if (error != 0)
                                return error;
                        plan->count += 2;
                }
        }
        if (images->agfl_dirty) {
                error = encode_free_buffer(plan->vectors + plan->count, images->agfl_format,
                    images->agfl, base * fs_basic + 3 * ss_basic, ss, XFS_BLFT_AGFL);
                if (error != 0)
                        return error;
                plan->count += 2;
        }
        for (leaves = plan->leaves; leaves != previous; leaves = leaves->next) {
                for (unsigned i = leaves->count - leaves->retired; i < leaves->count; i++) {
                        struct free_leaf_image *leaf = &leaves->leaf[i];
                        int bytes = xfs_log_encode_cancel_buffer(leaf->format, sizeof(leaf->format),
                            (base + leaf->agb) * fs_basic, fs_basic);

                        if (bytes < 0)
                                return EIO;
                        plan->vectors[plan->count++] = (struct xfs_log_vector){ leaf->format, bytes };
                }
        }
        return 0;
}

static size_t
gather_group_ranges(const struct buffer_scan *s, uint32_t group, uint64_t *ranges, int all)
{
        const unsigned shift = s->r->ag_shift;
        const uint64_t base = (uint64_t)group << shift;
        size_t count = 0;

        for (unsigned slot = 0; slot < REPLAY_BUCKETS; slot++) {
                for (const struct active_intent *i = s->intent[slot]; i != NULL; i = i->next) {
                        const unsigned char *p = i->extents;

                        if (!all && !i->selected)
                                continue;
                        for (uint32_t j = 0; j < i->count; j++, p += i->stride) {
                                uint64_t fsb = xfs_le64(p);

                                if ((fsb >> shift) == group)
                                        ranges[count++] = ((fsb - base) << 32) | xfs_le32(p + 8);
                        }
                }
        }
        return count;
}

static int
encode_free_completions(const struct buffer_scan *s, struct xfs_replay_free *plan,
    unsigned char *efd, size_t space)
{
        for (unsigned slot = 0; slot < REPLAY_BUCKETS; slot++) {
                for (const struct active_intent *i = s->intent[slot]; i != NULL; i = i->next) {
                        const struct xfs_log_extent_item item = {
                            i->id, i->count, i->stride, i->extents
                        };

                        if (!i->selected)
                                continue;
                        int bytes = xfs_log_encode_efd(efd, space, &item);

                        if (bytes < 0)
                                return EIO;
                        plan->vectors[plan->count++] = (struct xfs_log_vector){ efd, bytes };
                        efd += bytes;
                        space -= (size_t)bytes;
                }
        }
        return 0;
}

/*
 * Before a batch completes only some of the pending intents, check that
 * no two pending extents overlap. A conflict found only by a later batch
 * would come after an earlier batch had already been published.
 */
static int
check_pending_overlap(const struct buffer_scan *s, size_t extents)
{
        const struct xfs_recovery *r = s->r;
        const size_t map_bytes = (r->ag_count + 7) / 8;
        const size_t range_bytes = extents * sizeof(uint64_t);
        unsigned char *seen = kmem_zalloc(map_bytes, KM_NOSLEEP);
        uint64_t *ranges = kmem_alloc(range_bytes, KM_NOSLEEP);
        int error = seen == NULL || ranges == NULL ? ENOMEM : 0;

        for (unsigned slot = 0; slot < REPLAY_BUCKETS && error == 0; slot++) {
                for (const struct active_intent *i = s->intent[slot];
                    i != NULL && error == 0; i = i->next) {
                        const unsigned char *p = i->extents;

                        for (uint32_t j = 0; j < i->count && error == 0; j++, p += i->stride) {
                                uint32_t group = (uint32_t)(xfs_le64(p) >> r->ag_shift);

                                if (seen[group / 8] & (1u << (group % 8)))
                                        continue;
                                seen[group / 8] |= 1u << (group % 8);
                                size_t count = gather_group_ranges(s, group, ranges, 1);

                                sort_keys(ranges, count);
                                for (size_t k = 1; k < count; k++)
                                        if ((ranges[k - 1] >> 32) + (uint32_t)ranges[k - 1] >
                                            ranges[k] >> 32)
                                                error = EIO;
                        }
                }
        }
        if (seen != NULL)
                kmem_free(seen, map_bytes);
        if (ranges != NULL)
                kmem_free(ranges, range_bytes);
        return error;
}

static void
remove_group(uint32_t *groups, size_t *n_groups, uint32_t group)
{
        size_t pos = 0;

        while (pos < *n_groups && groups[pos] != group)
                pos++;
        if (pos == *n_groups)
                return;
        memmove(groups + pos, groups + pos + 1, (*n_groups - pos - 1) * sizeof(groups[0]));
        (*n_groups)--;
}

/*
 * Complete pending intents in one checkpoint. Whole intents are taken in
 * bucket order while the journal record has room; with whole set, every
 * intent must fit. The plan records whether any intent was left over.
 */
static int
prepare_free_batch(struct buffer_scan *s, struct xfs_replay_free **out, int whole)
{
        const struct xfs_recovery *r = s->r;
        const unsigned ss = r->log_sector_step * r->dev->bd_secsize;
        const unsigned group_bytes = 2 * XFS_BLOCK_SIZE + ss +
            FREE_AG_BUFFERS * FREE_BUFFER_OVERHEAD;
        const size_t sb_vectors = r->lazy_counts ? 0 : 2;
        size_t payload = XFS_LOG_CHECKPOINT_OVERHEAD +
            (sb_vectors ? ss + FREE_BUFFER_OVERHEAD : 0);
        uint32_t groups[XFS_LOG_MAXDATA / (2 * XFS_BLOCK_SIZE)];
        uint32_t added[sizeof(groups) / sizeof(groups[0])];
        size_t n_groups = 0, extents = 0, all_extents = 0, completion_bytes = 0;
        size_t selected = 0, skipped = 0;
        uint64_t freed = 0;
        int error = 0;

        /* Choose the intents, and collect their groups in publication order. */
        for (unsigned slot = 0; slot < REPLAY_BUCKETS; slot++) {
                for (struct active_intent *i = s->intent[slot]; i != NULL; i = i->next) {
                        size_t bytes = 16 + (size_t)i->count * 16;
                        size_t trial = payload + bytes + XFS_LOG_OP_SIZE, n_added = 0;
                        const unsigned char *p = i->extents;
                        int fits = trial <= r->record_size;

                        all_extents += i->count;
                        i->selected = 0;
                        for (uint32_t j = 0; j < i->count && fits; j++, p += i->stride) {
                                uint32_t group = (uint32_t)(xfs_le64(p) >> r->ag_shift);
                                size_t pos = 0;

                                while (pos < n_groups && groups[pos] < group)
                                        pos++;
                                if (pos < n_groups && groups[pos] == group)
                                        continue;
                                trial += group_bytes;
                                if (trial > r->record_size ||
                                    n_groups == sizeof(groups) / sizeof(groups[0])) {
                                        fits = 0;
                                        break;
                                }
                                memmove(groups + pos + 1, groups + pos,
                                    (n_groups - pos) * sizeof(groups[0]));
                                groups[pos] = group;
                                n_groups++;
                                added[n_added++] = group;
                        }
                        if (!fits) {
                                if (whole)
                                        return ENOSPC;
                                while (n_added != 0)
                                        remove_group(groups, &n_groups, added[--n_added]);
                                skipped++;
                                continue;
                        }
                        payload = trial;
                        completion_bytes += bytes;
                        extents += i->count;
                        i->selected = 1;
                        selected++;
                }
        }
        if (selected == 0)
                return ENOSPC;
        if (skipped != 0) {
                error = check_pending_overlap(s, all_extents);
                if (error != 0)
                        return error;
        }

        size_t extra = (r->record_size - payload) / (XFS_LOG_OP_SIZE + FREE_FORMAT_SIZE);
        size_t capacity = sb_vectors + 2 * FREE_AG_BUFFERS * n_groups + extra + s->pending;
        size_t range_bytes = extents * sizeof(uint64_t);
        size_t plan_bytes = sizeof(struct xfs_replay_free) +
            capacity * sizeof(struct xfs_log_vector) +
            n_groups * sizeof(struct free_ag_images) + completion_bytes;
        struct xfs_replay_free *plan = kmem_alloc(plan_bytes, KM_NOSLEEP);

        if (plan == NULL)
                return ENOMEM;
        plan->size = plan_bytes;
        plan->count = sb_vectors;
        plan->leaves = NULL;
        plan->remaining = skipped != 0;
        uint64_t *ranges = kmem_alloc(range_bytes, KM_NOSLEEP);
        struct free_ag_images *images = (struct free_ag_images *)(plan->vectors + capacity);

        if (ranges == NULL) {
                error = ENOMEM;
                goto out;
        }
        for (size_t i = 0; i < n_groups; i++) {
                size_t pending = gather_group_ranges(s, groups[i], ranges, 0);

                sort_keys(ranges, pending);
                error = prepare_group_free(s, groups[i], ranges, pending, &images[i], plan,
                    &freed, &payload);
                if (error != 0)
                        goto out;
        }
        if (sb_vectors != 0) {
                uint64_t blocks = volume_basic_blocks(r) / (XFS_BLOCK_SIZE / XFS_LOG_BASIC);

                error = read_afterimage(s, 0, ss, plan->sb);
                if (error != 0)
                        goto out;
                uint64_t fdblocks = xfs_be64(plan->sb + 144);

                if (freed > blocks || fdblocks > blocks - freed) {
                        error = EIO;
                        goto out;
                }
                fdblocks += freed;
                store_be32(plan->sb + 144, (uint32_t)(fdblocks >> 32));
                store_be32(plan->sb + 148, (uint32_t)fdblocks);
                error = encode_free_buffer(plan->vectors, plan->sb_format, plan->sb,
                    0, ss, XFS_BLFT_SB);
                if (error != 0)
                        goto out;
        }
        error = encode_free_completions(s, plan, (unsigned char *)(images + n_groups),
            completion_bytes);
        if (error == 0)
                *out = plan;
out:
        if (ranges != NULL)
                kmem_free(ranges, range_bytes);
        if (error != 0)
                xfs_recovery_free_extent_plan(plan);
        return error;
}

int
xfs_recovery_prepare_free(struct xfs_recovery *r, struct xfs_replay_free **out,
    const struct xfs_log_vector **vectors, size_t *count)
{
        struct buffer_scan *s;
        struct xfs_replay_free *plan = NULL;
        int error;

        *out = NULL;
        *vectors = NULL;
        *count = 0;
        r->free_remaining = 0;
        r->walked = 0;
        s = kmem_zalloc(sizeof(*s), KM_NOSLEEP);
        if (s == NULL)
                return ENOMEM;
        error = scan_replay(r, s, 1, NULL);
        if (error == 0)
                error = prepare_free_batch(s, &plan, 0);
        free_scan(s, NULL);
        if (error != 0) {
                r->walked = 0;
                return error;
        }
        r->free_remaining = plan->remaining;
        r->needs_staging = 0;
        *out = plan;
        *vectors = plan->vectors;
        *count = plan->count;
        return 0;
}

void
xfs_recovery_free_extent_plan(struct xfs_replay_free *plan)
{
        if (plan == NULL)
                return;
        while (plan->leaves != NULL) {
                struct free_leaf_images *leaves = plan->leaves;

                plan->leaves = leaves->next;
                kmem_free(leaves, free_leaf_images_size(leaves->count));
        }
        kmem_free(plan, plan->size);
}
