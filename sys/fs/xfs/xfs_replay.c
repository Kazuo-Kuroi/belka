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
#define SB_MAGIC 0x58465342u
#define BMAP_MAGIC 0x424d4150u
#define BMAP_LONG_HEADER 24
#define BMAP_ROOT_HEADER 4

struct buffer_cancel {
        struct buffer_cancel *next;
        uint64_t block, checkpoint;
        unsigned sectors;
};

struct active_intent {
        struct active_intent *next;
        uint64_t id;
        size_t extent_bytes;
        uint32_t count;
        unsigned stride;
        unsigned char extents[];
};

struct replay_sector {
        struct replay_sector *next;
        uint64_t block;
        unsigned char data[];
};

struct xfs_replay_buffers {
        struct replay_sector *sectors;
        struct xfs_recovery_write *writes;
        size_t count;
        unsigned sector_size;
};

struct buffer_scan {
        const struct xfs_recovery *r;
        struct buffer_cancel *cancel[REPLAY_BUCKETS];
        struct active_intent *intent[REPLAY_BUCKETS];
        size_t pending;
        struct replay_sector *staged[REPLAY_BUCKETS];
        uint64_t checkpoint;
        size_t count;
        int collect_cancels, keep_extents;
};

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
        apply = !s->collect_cancels && !is_cancelled(s, block, sectors);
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
        return copied == marked ? 0 : EIO;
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
        int error;

        if (format->length != 56 || core == NULL || core->length != XFS_DINODE_CORE)
                return EIO;
        fields = xfs_le32(p + 4);
        df = fields & XFS_ILOG_DATA;
        af = fields & XFS_ILOG_ATTR;
        ibytes = xfs_le16(p + 10);
        abytes = xfs_le16(p + 8);
        if ((fields & ~(XFS_ILOG_CORE | XFS_ILOG_DATA | XFS_ILOG_ATTR)) != 0 ||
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
        size = xfs_le64(d + 56);
        blocks = xfs_le64(d + 64);
        capacity = r->inode_size - XFS_INODE_CORE;
        split = d[82] ? d[82] * 8u : capacity;
        if (xfs_le16(d) != XFS_INODE_MAGIC || d[4] != 2 ||
            (xfs_le16(d + 90) & 1) || size > INT64_MAX ||
            blocks > volume_basic_blocks(r) / (XFS_BLOCK_SIZE / XFS_LOG_BASIC) ||
            (uint64_t)xfs_le32(d + 76) + xfs_le16(d + 80) > blocks ||
            d[5] < XFS_LOCAL || d[5] > XFS_BTREE || split > capacity ||
            (d[82] && (split == capacity || d[83] < XFS_LOCAL || d[83] > XFS_BTREE)) ||
            (!d[82] && (af || xfs_le16(d + 80))) ||
            xfs_le32(d + 36) >= 1000000000 || xfs_le32(d + 44) >= 1000000000 ||
            xfs_le32(d + 52) >= 1000000000 ||
            (mode != S_IFREG && mode != S_IFDIR && mode != S_IFLNK) ||
            (d[5] == XFS_LOCAL && (mode == S_IFREG || size > split || xfs_le32(d + 76))) ||
            (df == XFS_ILOG_DDATA && ibytes != size) ||
            (df == XFS_ILOG_DEXT && ibytes != (uint64_t)xfs_le32(d + 76) * 16) ||
            (af == XFS_ILOG_AEXT && abytes != xfs_le16(d + 80) * 16u))
                return EIO;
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
        unsigned char *home;

        error = get_sector(s, block, offset, &home);
        if (error != 0)
                return error;
        if (xfs_be16(home) != XFS_INODE_MAGIC || home[4] != 2)
                return EIO;
        unsigned flushed = xfs_be16(home + 30), logged = xfs_le16(d + 30);

        if (logged < flushed && !(flushed == UINT16_MAX && logged < UINT16_MAX / 2))
                return 0;
        xfs_log_inode_core(home, d);
        error = stage_fork(s, block, offset + XFS_INODE_CORE, &data);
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

        s->checkpoint++;
        /* Allocation buffers precede inode cores, and unlinked pointers go last. */
        for (unsigned pass = 0; pass < (s->collect_cancels ? 1u : 3u); pass++) {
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
                        if (!s->collect_cancels && pass != order) {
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
scan_ag_headers(const struct buffer_scan *s, unsigned char *scratch, uint64_t counts[3])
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
                for (unsigned i = 0; i < XFS_AGI_BUCKETS; i++)
                        if (xfs_be32(agi + XFS_AGI_UNLINK + i * 4) != NULL_AGINO)
                                return EOPNOTSUPP;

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
finish_scan(struct buffer_scan *s, int deferred)
{
        const struct xfs_recovery *r = s->r;
        const unsigned size = r->log_sector_step * r->dev->bd_secsize;
        unsigned char *scratch = kmem_alloc(size, KM_NOSLEEP);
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

        if (xfs_be32(sb) != SB_MAGIC || (xfs_be16(sb + 100) & 15u) != 4 ||
            xfs_be64(sb + 8) != volume_basic_blocks(r) / (XFS_BLOCK_SIZE / XFS_LOG_BASIC) ||
            xfs_be32(sb + 84) != r->ag_blocks || xfs_be32(sb + 88) != r->ag_count ||
            !!(features & XFS_V4_LAZYSB) != r->lazy_counts) {
                error = EIO;
                goto out;
        }
        for (unsigned i = 0; i < 3; i++)
                old[i] = xfs_be64(sb + 128 + i * 8);
        error = scan_ag_headers(s, scratch, counts);
        if (error != 0 || !r->lazy_counts)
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
        kmem_free(scratch, size);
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
scan_replay(struct xfs_recovery *r, struct buffer_scan *s, int deferred)
{
        int error;

        s->r = r;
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
        return error != 0 ? error : finish_scan(s, deferred);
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
        error = scan_replay(r, s, 0);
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
#define FREE_FORMAT_SIZE 24
#define FREE_BUFFER_OVERHEAD (2 * XFS_LOG_OP_SIZE + FREE_FORMAT_SIZE)
#define FREE_AG_BUFFERS 3
#define FREE_SPLIT_BLOCKS 4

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
        struct free_leaf_images *leaves;
        unsigned char sb_format[FREE_FORMAT_SIZE];
        unsigned char sb[XFS_BLOCK_SIZE];
        struct xfs_log_vector vectors[];
};

struct free_ag_images {
        unsigned char format[FREE_AG_BUFFERS][FREE_FORMAT_SIZE];
        unsigned char data[FREE_AG_BUFFERS][XFS_BLOCK_SIZE];
        unsigned char agfl_format[FREE_FORMAT_SIZE];
        unsigned char agfl[XFS_BLOCK_SIZE];
};

struct alloc_ag {
        uint64_t fsb, base;
        const unsigned char *agf, *agfl;
        unsigned slots;
        uint32_t inode_root;
};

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

/* Verify the count tree in (extent length, start block) order. */
static int
check_count_leaf(const unsigned char *bno, const unsigned char *cnt)
{
        const unsigned count = xfs_be16(bno + 6);
        const unsigned char *rec = bno + ALLOC_HEADER;
        const unsigned char *dst = cnt + ALLOC_HEADER;
        uint64_t *keys = kmem_alloc(ALLOC_LEAF_MAX * sizeof(*keys), KM_NOSLEEP);
        int error = 0;

        if (keys == NULL)
                return ENOMEM;
        for (unsigned i = 0; i < count; i++, rec += ALLOC_RECORD)
                keys[i] = (uint64_t)xfs_be32(rec + 4) << 32 | xfs_be32(rec);
        sort_keys(keys, count);
        for (unsigned i = 0; i < count; i++, dst += ALLOC_RECORD) {
                uint32_t start = (uint32_t)keys[i], length = (uint32_t)(keys[i] >> 32);

                if (xfs_be32(dst) != start || xfs_be32(dst + 4) != length) {
                        error = EIO;
                        break;
                }
        }
        kmem_free(keys, ALLOC_LEAF_MAX * sizeof(*keys));
        return error;
}

static int
check_free_ranges(const struct xfs_recovery *r, const struct alloc_ag *ag,
    const uint64_t *ranges, size_t count,
    const struct free_leaf_images *leaves)
{
        const unsigned char *agf = ag->agf;
        const unsigned fl_first = xfs_be32(agf + 40), fl_count = xfs_be32(agf + 48);
        const unsigned children = leaves != NULL ? leaves->count : 0;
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
        for (unsigned i = 0; i < children; i++)
                reserved[3 + i] = leaves->leaf[i].agb;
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

/* The pending ranges precede the original records in block number order. */
static int
merge_free_ranges(unsigned char *agf, uint64_t *ranges, size_t pending,
    size_t count, size_t *count_out)
{
        uint32_t ag_length = xfs_be32(agf + 12), previous = 0, longest = 0;
        uint64_t total = 0;
        size_t merged = 0;

        for (size_t i = 0; i < count; i++) {
                uint64_t range = ranges[pending + i];
                uint32_t start = (uint32_t)(range >> 32), length = (uint32_t)range;

                if (start >= ag_length || length == 0 || length > ag_length - start ||
                    (i != 0 && start <= previous))
                        return EIO;
                previous = start + length;
                total += length;
                if (length > longest)
                        longest = length;
        }
        if (total != xfs_be32(agf + 52) || longest != xfs_be32(agf + 56))
                return EIO;
        sort_keys(ranges, pending + count);
        total = 0;
        for (size_t i = 0; i < pending + count; i++) {
                uint32_t start = (uint32_t)(ranges[i] >> 32), length = (uint32_t)ranges[i];

                /* The EFI decoder and the original-leaf checks bounded these ranges. */
                if (merged != 0 && start < previous)
                        return EIO;
                if (merged != 0 && start == previous)
                        ranges[merged - 1] += length;
                else
                        ranges[merged++] = ranges[i];
                total += length;
                previous = start + length;
        }
        longest = 0;
        for (size_t i = 0; i < merged; i++)
                if ((uint32_t)ranges[i] > longest)
                        longest = (uint32_t)ranges[i];
        store_be32(agf + 52, (uint32_t)total);
        store_be32(agf + 56, longest);
        *count_out = merged;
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
split_alloc_root(unsigned char *root, unsigned char *left, unsigned char *right,
    const uint32_t *children, const uint64_t *ranges, size_t count, int by_count)
{
        uint32_t magic = xfs_be32(root);
        size_t middle = count / 2;

        memset(left, 0, XFS_BLOCK_SIZE);
        store_be32(left, magic);
        store_be32(left + 8, UINT32_MAX);
        store_be32(left + 12, children[1]);
        write_alloc_records(left, ranges, middle, by_count);

        memset(right, 0, XFS_BLOCK_SIZE);
        store_be32(right, magic);
        store_be32(right + 8, children[0]);
        store_be32(right + 12, UINT32_MAX);
        write_alloc_records(right, ranges + middle, count - middle, by_count);

        memset(root, 0, XFS_BLOCK_SIZE);
        store_be32(root, magic);
        store_be32(root + 4, (1u << 16) | 2);
        store_be32(root + 8, UINT32_MAX);
        store_be32(root + 12, UINT32_MAX);
        memcpy(root + ALLOC_HEADER, left + ALLOC_HEADER, ALLOC_RECORD);
        memcpy(root + ALLOC_HEADER + ALLOC_RECORD, right + ALLOC_HEADER, ALLOC_RECORD);
        store_be32(root + ALLOC_PTR_OFFSET, children[0]);
        store_be32(root + ALLOC_PTR_OFFSET + 4, children[1]);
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
check_count_children(const struct free_leaf_image *leaves, unsigned nleaves,
    const uint64_t *keys, size_t count)
{
        size_t used = 0;

        for (unsigned i = 0; i < nleaves; i++) {
                const unsigned char *leaf = leaves[i].data;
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

        /* Below the minimum for two children, the root holds all records. */
        if (max < 2 && records <= ALLOC_LEAF_MAX) {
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

        if (nleaves == 0) {
                memset(root, 0, XFS_BLOCK_SIZE);
                store_be32(root, magic);
                store_be32(root + 8, UINT32_MAX);
                store_be32(root + 12, UINT32_MAX);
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
                        memset(leaf->data, 0, XFS_BLOCK_SIZE);
                        store_be32(leaf->data, magic);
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
retire_alloc_leaves(unsigned char *agfl, unsigned slots, unsigned *last,
    const struct free_leaf_image *old, unsigned first, unsigned count,
    struct free_leaf_image **retired)
{
        for (unsigned i = first; i < count; i++) {
                *last = (*last + 1) % slots;
                store_be32(agfl + *last * 4, old[i].agb);
                (*retired)->agb = old[i].agb;
                (*retired)++;
        }
}

static int
rewrite_two_level(struct buffer_scan *s, const struct alloc_ag *ag,
    struct free_ag_images *images, const uint64_t *pending_ranges, size_t pending,
    struct xfs_replay_free *plan, size_t *payload, struct free_leaf_images **out)
{
        unsigned char *agf = images->data[0], *bno = images->data[1], *cnt = images->data[2];
        const unsigned nbno = xfs_be16(bno + 6), ncnt = xfs_be16(cnt + 6);
        const unsigned sector_size = ag->slots * 4;
        unsigned first = xfs_be32(agf + 40), last = xfs_be32(agf + 44);
        unsigned fl_count = xfs_be32(agf + 48), new_bno, new_cnt;
        size_t old_bytes = free_leaf_images_size(nbno + ncnt);
        struct free_leaf_images *old = kmem_alloc(old_bytes, KM_NOSLEEP);
        size_t max = (size_t)nbno * ALLOC_LEAF_MAX;
        size_t bytes = (pending + 2 * max) * sizeof(uint64_t);
        uint64_t *ranges = NULL, *keys;
        size_t old_count = 0, count;
        int error;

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
        keys = ranges + pending + max;
        memcpy(ranges, pending_ranges, pending * sizeof(*ranges));
        for (unsigned i = 0; i < nbno; i++)
                old_count += read_alloc_records(bno_leaves[i].data, ranges + pending + old_count);
        memcpy(keys, ranges + pending, old_count * sizeof(*keys));
        sort_count_ranges(keys, old_count);
        error = check_count_children(cnt_leaves, ncnt, keys, old_count);
        if (error == 0)
                error = merge_free_ranges(agf, ranges, pending, old_count, &count);
        if (error == 0)
                error = check_free_ranges(s->r, ag, ranges, count, old);
        if (error == 0)
                error = alloc_leaf_count(count, nbno, &new_bno);
        if (error == 0)
                error = alloc_leaf_count(count, ncnt, &new_cnt);
        if (error != 0)
                goto out;

        unsigned taken = (new_bno > nbno ? new_bno - nbno : 0) +
            (new_cnt > ncnt ? new_cnt - ncnt : 0);
        unsigned retired = (nbno > new_bno ? nbno - new_bno : 0) +
            (ncnt > new_cnt ? ncnt - new_cnt : 0);

        if (taken > fl_count || fl_count - taken + retired > ag->slots) {
                error = ENOSPC;
                goto out;
        }
        if (retired != 0)
                *payload += sector_size + FREE_BUFFER_OVERHEAD;
        error = reserve_free_leaves(s->r, plan, new_bno + new_cnt, retired, payload, out);
        if (error != 0)
                goto out;
        struct free_leaf_image *leaves = (*out)->leaf;

        resize_alloc_leaves(bno, bno_leaves, nbno, leaves, new_bno, ag, &first,
            ranges, count, 0);
        sort_count_ranges(ranges, count);
        resize_alloc_leaves(cnt, cnt_leaves, ncnt, leaves + new_bno, new_cnt, ag, &first,
            ranges, count, 1);
        if (retired != 0) {
                struct free_leaf_image *cancels = leaves + new_bno + new_cnt;

                memcpy(images->agfl, ag->agfl, sector_size);
                retire_alloc_leaves(images->agfl, ag->slots, &last,
                    bno_leaves, new_bno, nbno, &cancels);
                retire_alloc_leaves(images->agfl, ag->slots, &last,
                    cnt_leaves, new_cnt, ncnt, &cancels);
        }
        if (taken != 0 || retired != 0) {
                store_be32(agf + 28, new_bno == 0 ? 1 : 2);
                store_be32(agf + 32, new_cnt == 0 ? 1 : 2);
                store_be32(agf + 40, first);
                store_be32(agf + 44, last);
                store_be32(agf + 48, fl_count - taken + retired);
                store_be32(agf + 60, new_bno + new_cnt);
        }
out:
        kmem_free(ranges, bytes);
        kmem_free(old, old_bytes);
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

static int
prepare_group_free(struct buffer_scan *s, uint64_t ag, uint64_t *ranges,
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
        unsigned char *agf = images->data[0], *bno = images->data[1], *cnt = images->data[2];
        unsigned char *agi, *agfl;
        struct free_leaf_images *leaves = NULL;
        int error;

        error = read_afterimage(s, blocks[0], ss, agf);
        if (error != 0)
                return error;
        if (xfs_be32(agf) != AGF_MAGIC || xfs_be32(agf + 4) != 1 ||
            xfs_be32(agf + 8) != ag ||
            xfs_be32(agf + 12) != (remaining < r->ag_blocks ? remaining : r->ag_blocks))
                return EIO;
        unsigned depth = xfs_be32(agf + 28);

        if ((depth != 1 && depth != 2) || xfs_be32(agf + 32) != depth)
                return EOPNOTSUPP;
        if (depth == 1 && r->lazy_counts && xfs_be32(agf + 60) != 0)
                return EIO;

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
        uint32_t old_free = xfs_be32(agf + 52);

        if (depth == 2) {
                if (!alloc_internal_root(bno, ABTB_MAGIC) || !alloc_internal_root(cnt, ABTC_MAGIC))
                        return EIO;
                unsigned nbno = xfs_be16(bno + 6), ncnt = xfs_be16(cnt + 6);

                if (r->lazy_counts && xfs_be32(agf + 60) != nbno + ncnt)
                        return EIO;
                error = rewrite_two_level(s, &geometry, images, ranges, pending,
                    plan, payload, &leaves);
                if (error != 0)
                        return error;
        } else {
                size_t count;

                if (!alloc_leaf(bno, ABTB_MAGIC) || !alloc_leaf(cnt, ABTC_MAGIC) ||
                    xfs_be16(bno + 6) != xfs_be16(cnt + 6))
                        return EIO;
                error = check_count_leaf(bno, cnt);
                if (error == 0) {
                        unsigned old_count = read_alloc_records(bno, ranges + pending);

                        error = merge_free_ranges(agf, ranges, pending, old_count, &count);
                }
                if (error == 0)
                        error = check_free_ranges(r, &geometry, ranges, count, NULL);
                if (error != 0)
                        return error;
                if (count > 2 * ALLOC_LEAF_MAX)
                        return EOPNOTSUPP;
                if (count > ALLOC_LEAF_MAX) {
                        uint32_t children[FREE_SPLIT_BLOCKS];

                        if (fl_count < FREE_SPLIT_BLOCKS)
                                return ENOSPC;
                        error = reserve_free_leaves(r, plan, FREE_SPLIT_BLOCKS, 0, payload, &leaves);
                        if (error != 0)
                                return error;
                        for (unsigned i = 0; i < FREE_SPLIT_BLOCKS; i++) {
                                children[i] = xfs_be32(agfl + ((first + i) % slots) * 4);
                                leaves->leaf[i].agb = children[i];
                        }
                        split_alloc_root(bno, leaves->leaf[0].data, leaves->leaf[1].data, children,
                            ranges, count, 0);
                        sort_count_ranges(ranges, count);
                        split_alloc_root(cnt, leaves->leaf[2].data, leaves->leaf[3].data,
                            children + 2, ranges, count, 1);
                        store_be32(agf + 28, 2);
                        store_be32(agf + 32, 2);
                        store_be32(agf + 40, (first + FREE_SPLIT_BLOCKS) % slots);
                        store_be32(agf + 48, fl_count - FREE_SPLIT_BLOCKS);
                        store_be32(agf + 60, FREE_SPLIT_BLOCKS);
                } else {
                        write_alloc_records(bno, ranges, count, 0);
                        sort_count_ranges(ranges, count);
                        write_alloc_records(cnt, ranges, count, 1);
                }
        }
        for (unsigned i = 0; i < FREE_AG_BUFFERS; i++) {
                error = encode_free_buffer(plan->vectors + plan->count, images->format[i],
                    images->data[i], blocks[i], sizes[i], types[i]);
                if (error != 0)
                        return error;
                plan->count += 2;
        }
        if (leaves != NULL) {
                unsigned live = leaves->count - leaves->retired;

                for (unsigned i = 0; i < live; i++) {
                        struct free_leaf_image *leaf = &leaves->leaf[i];

                        error = encode_free_buffer(plan->vectors + plan->count, leaf->format,
                            leaf->data, (base + leaf->agb) * fs_basic, XFS_BLOCK_SIZE, XFS_BLFT_BTREE);
                        if (error != 0)
                                return error;
                        plan->count += 2;
                }
                if (leaves->retired != 0) {
                        error = encode_free_buffer(plan->vectors + plan->count, images->agfl_format,
                            images->agfl, base * fs_basic + 3 * ss_basic, ss, XFS_BLFT_AGFL);
                        if (error != 0)
                                return error;
                        plan->count += 2;
                }
                for (unsigned i = live; i < leaves->count; i++) {
                        struct free_leaf_image *leaf = &leaves->leaf[i];
                        int bytes = xfs_log_encode_cancel_buffer(leaf->format, sizeof(leaf->format),
                            (base + leaf->agb) * fs_basic, fs_basic);

                        if (bytes < 0)
                                return EIO;
                        plan->vectors[plan->count++] = (struct xfs_log_vector){ leaf->format, bytes };
                }
        }
        *freed += xfs_be32(agf + 52) - old_free;
        return 0;
}

static size_t
gather_group_ranges(const struct buffer_scan *s, uint32_t group, uint64_t *ranges)
{
        const unsigned shift = s->r->ag_shift;
        const uint64_t base = (uint64_t)group << shift;
        size_t count = 0;

        for (unsigned slot = 0; slot < REPLAY_BUCKETS; slot++) {
                for (const struct active_intent *i = s->intent[slot]; i != NULL; i = i->next) {
                        const unsigned char *p = i->extents;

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

static int
prepare_free_batch(struct buffer_scan *s, struct xfs_replay_free **out)
{
        const struct xfs_recovery *r = s->r;
        const unsigned ss = r->log_sector_step * r->dev->bd_secsize;
        const unsigned group_bytes = 2 * XFS_BLOCK_SIZE + ss +
            FREE_AG_BUFFERS * FREE_BUFFER_OVERHEAD;
        const size_t sb_vectors = r->lazy_counts ? 0 : 2;
        size_t payload = XFS_LOG_CHECKPOINT_OVERHEAD +
            (sb_vectors ? ss + FREE_BUFFER_OVERHEAD : 0);
        uint32_t groups[XFS_LOG_MAXDATA / (2 * XFS_BLOCK_SIZE)];
        size_t n_groups = 0, extents = 0, completion_bytes = 0;
        uint64_t freed = 0;
        int error = 0;

        /* Count the full record and collect group numbers in publication order. */
        for (unsigned slot = 0; slot < REPLAY_BUCKETS; slot++) {
                for (const struct active_intent *i = s->intent[slot]; i != NULL; i = i->next) {
                        size_t bytes = 16 + (size_t)i->count * 16;
                        const unsigned char *p = i->extents;

                        payload += bytes + XFS_LOG_OP_SIZE;
                        if (payload > r->record_size)
                                return ENOSPC;
                        completion_bytes += bytes;
                        extents += i->count;
                        for (uint32_t j = 0; j < i->count; j++, p += i->stride) {
                                uint32_t group = (uint32_t)(xfs_le64(p) >> r->ag_shift);
                                size_t pos = 0;

                                while (pos < n_groups && groups[pos] < group)
                                        pos++;
                                if (pos < n_groups && groups[pos] == group)
                                        continue;
                                payload += group_bytes;
                                if (payload > r->record_size ||
                                    n_groups == sizeof(groups) / sizeof(groups[0]))
                                        return ENOSPC;
                                memmove(groups + pos + 1, groups + pos,
                                    (n_groups - pos) * sizeof(groups[0]));
                                groups[pos] = group;
                                n_groups++;
                        }
                }
        }

        size_t extra = (r->record_size - payload) / (XFS_LOG_OP_SIZE + FREE_FORMAT_SIZE);
        size_t capacity = sb_vectors + 2 * FREE_AG_BUFFERS * n_groups + extra + s->pending;
        size_t range_bytes = (extents + ALLOC_LEAF_MAX) * sizeof(uint64_t);
        size_t plan_bytes = sizeof(struct xfs_replay_free) +
            capacity * sizeof(struct xfs_log_vector) +
            n_groups * sizeof(struct free_ag_images) + completion_bytes;
        struct xfs_replay_free *plan = kmem_alloc(plan_bytes, KM_NOSLEEP);

        if (plan == NULL)
                return ENOMEM;
        plan->size = plan_bytes;
        plan->count = sb_vectors;
        plan->leaves = NULL;
        uint64_t *ranges = kmem_alloc(range_bytes, KM_NOSLEEP);
        struct free_ag_images *images = (struct free_ag_images *)(plan->vectors + capacity);

        if (ranges == NULL) {
                error = ENOMEM;
                goto out;
        }
        for (size_t i = 0; i < n_groups; i++) {
                size_t pending = gather_group_ranges(s, groups[i], ranges);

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
        r->walked = 0;
        s = kmem_zalloc(sizeof(*s), KM_NOSLEEP);
        if (s == NULL)
                return ENOMEM;
        error = scan_replay(r, s, 1);
        if (error == 0)
                error = prepare_free_batch(s, &plan);
        free_scan(s, NULL);
        if (error != 0) {
                r->walked = 0;
                return error;
        }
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
