/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* Stage ordinary V4 buffer redo as private filesystem-sector after-images. */
#include <sys/blkdev.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/systm.h>

#include "fs/xfs/xfs.h"

#define REPLAY_BUCKETS 128

struct buffer_cancel {
        struct buffer_cancel *next;
        uint64_t block, checkpoint;
        unsigned sectors;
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

static int
apply_chunk(struct buffer_scan *s, uint64_t block, unsigned offset,
    const unsigned char *data)
{
        struct blkdev *dev = s->r->dev;
        unsigned size = s->r->log_sector_step * dev->bd_secsize;
        unsigned step = size / XFS_LOG_BASIC;
        unsigned bytes = offset % size;
        uint64_t sector = block + (offset / size) * step;
        unsigned slot = hash_block(sector);
        struct replay_sector *p;

        for (p = s->staged[slot]; p != NULL && p->block != sector; p = p->next)
                continue;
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
        memcpy(p->data + bytes, data, XFS_BUF_CHUNK);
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
        const unsigned device_step = s->r->dev->bd_secsize / XFS_LOG_BASIC;
        const unsigned step = s->r->log_sector_step * device_step;
        const uint64_t limit = s->r->blocks * device_step;
        const uint64_t log = s->r->log_first * device_step;
        const uint64_t log_end = log + s->r->log_sectors * device_step;
        unsigned marked = 0, bit = 0, copied = 0;
        int cancelled, apply;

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
        if (sectors == 0 || sectors > XFS_BUF_MAX_BYTES / XFS_LOG_BASIC ||
            block >= limit || sectors > limit - block || block % step ||
            sectors % step || (block < log_end && block + sectors > log) ||
            words != (chunks + 31) / 32 || r->length != 20 + words * 4u)
                return EIO;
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
        if (apply && (type == XFS_BLFT_DINO || (flags & XFS_BLF_INODE_BUF)))
                return EOPNOTSUPP;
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
                        if (apply) {
                                int error = apply_chunk(s, block, (bit + j) * XFS_BUF_CHUNK,
                                    r->bytes + j * XFS_BUF_CHUNK);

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

static int
stage_checkpoint(void *arg, uint32_t tid __unused, const struct xfs_log_region *r)
{
        struct buffer_scan *s = arg;

        s->checkpoint++;
        while (r != NULL) {
                if (r->length < 2 || xfs_le16(r->bytes) != XFS_LI_BUF)
                        return EOPNOTSUPP;
                int error = stage_buffer(s, &r);

                if (error != 0)
                        return error;
        }
        return 0;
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
        if (error == 0) {
                s->collect_cancels = 0;
                s->checkpoint = 0;
                error = xfs_recovery_walk(r, stage_checkpoint, s);
        }
        for (unsigned slot = 0; slot < REPLAY_BUCKETS; slot++) {
                while (s->cancel[slot] != NULL) {
                        struct buffer_cancel *c = s->cancel[slot];

                        s->cancel[slot] = c->next;
                        kmem_free(c, sizeof(*c));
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
