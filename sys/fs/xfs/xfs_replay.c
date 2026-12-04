/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* Stage ordinary V4 buffer redo as private filesystem-sector after-images. */
#include <sys/blkdev.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/stat.h>
#include <sys/systm.h>

#include "fs/xfs/xfs.h"

#define REPLAY_BUCKETS 128
#define NULL_AGINO UINT32_MAX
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
        int collect_cancels;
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
                        kmem_free(intent, sizeof(*intent));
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
        intent = kmem_alloc(sizeof(*intent), KM_NOSLEEP);
        if (intent == NULL)
                return ENOMEM;
        intent->next = NULL;
        intent->id = decoded.id;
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

static int
check_orphans(const struct buffer_scan *s)
{
        const struct xfs_recovery *r = s->r;
        const unsigned sector_size = r->log_sector_step * r->dev->bd_secsize;
        const unsigned device_step = r->dev->bd_secsize / XFS_LOG_BASIC;
        const unsigned step = sector_size / XFS_LOG_BASIC;
        const unsigned fs_step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        const uint64_t limit = volume_basic_blocks(r);
        unsigned char *scratch = kmem_alloc(sector_size, KM_NOSLEEP);
        int error = 0;

        if (scratch == NULL)
                return ENOMEM;
        for (uint32_t ag = 0; ag < r->ag_count; ag++) {
                uint64_t start = (uint64_t)ag * r->ag_blocks * fs_step;
                uint32_t length = (uint32_t)((limit - start) / fs_step);
                uint64_t block = start + 2 * step;
                const struct replay_sector *staged = find_sector(s, block);
                const unsigned char *agi = scratch;

                if ((limit - start) / fs_step > r->ag_blocks)
                        length = r->ag_blocks;
                if ((uint64_t)length * fs_step < 4 * step ||
                    !valid_destination(r, block, step)) {
                        error = EIO;
                        break;
                }
                if (staged != NULL) {
                        agi = staged->data;
                } else {
                        error = blkdev_read(r->dev, block / device_step,
                            scratch, r->log_sector_step);
                        if (error != 0)
                                break;
                }
                uint32_t count = xfs_be32(agi + 16);

                if (xfs_be32(agi) != XFS_AGI_MAGIC || xfs_be32(agi + 4) != 1 ||
                    xfs_be32(agi + 8) != ag || xfs_be32(agi + 12) != length ||
                    count > ((uint64_t)length << r->inop_shift) ||
                    xfs_be32(agi + 28) > count) {
                        error = EIO;
                        break;
                }
                for (unsigned i = 0; i < XFS_AGI_BUCKETS; i++)
                        if (xfs_be32(agi + XFS_AGI_UNLINK + i * 4) != NULL_AGINO) {
                                error = EOPNOTSUPP;
                                break;
                        }
                if (error != 0)
                        break;
        }
        kmem_free(scratch, sector_size);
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

int
xfs_recovery_stage_buffers(struct xfs_recovery *r, struct xfs_replay_buffers **out)
{
        struct buffer_scan *s = kmem_zalloc(sizeof(*s), KM_NOSLEEP);
        struct xfs_replay_buffers *plan;
        unsigned step = r->dev->bd_secsize / XFS_LOG_BASIC;
        int error = ENOMEM;

        *out = NULL;
        r->walked = 0;
        if (s == NULL)
                return error;
        plan = kmem_zalloc(sizeof(*plan), KM_NOSLEEP);
        if (plan == NULL) {
                kmem_free(s, sizeof(*s));
                return error;
        }
        plan->sector_size = r->log_sector_step * r->dev->bd_secsize;
        s->r = r;
        s->collect_cancels = 1;
        error = xfs_recovery_walk(r, stage_checkpoint, s);
        if (error == 0 && s->pending != 0)
                error = EOPNOTSUPP;
        if (error == 0) {
                s->collect_cancels = 0;
                s->checkpoint = 0;
                error = xfs_recovery_walk(r, stage_checkpoint, s);
                if (error == 0)
                        error = check_orphans(s);
        }
        for (unsigned slot = 0; slot < REPLAY_BUCKETS; slot++) {
                while (s->cancel[slot] != NULL) {
                        struct buffer_cancel *c = s->cancel[slot];

                        s->cancel[slot] = c->next;
                        kmem_free(c, sizeof(*c));
                }
                while (s->intent[slot] != NULL) {
                        struct active_intent *intent = s->intent[slot];

                        s->intent[slot] = intent->next;
                        kmem_free(intent, sizeof(*intent));
                }
                while (s->staged[slot] != NULL) {
                        struct replay_sector *p = s->staged[slot];

                        s->staged[slot] = p->next;
                        p->next = plan->sectors;
                        plan->sectors = p;
                }
        }
        plan->count = s->count;
        kmem_free(s, sizeof(*s));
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
