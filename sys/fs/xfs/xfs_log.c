/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* Find the V2 journal head and publish completed recovery. */
#include <sys/blkdev.h>
#include <sys/buf.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/systm.h>

#include "fs/xfs/xfs.h"

#define LOG_CHUNK       (64 * 1024)

struct log_end {
        uint32_t cycle, current;
        uint64_t at;
        uint64_t last;
        unsigned char header[XFS_LOG_BASIC];
};

struct log_append {
        uint64_t first;
        size_t sectors;
        const unsigned char *record;
};

static uint32_t
old_append_stamp(const struct log_append *append, uint64_t sector)
{
        return xfs_be32(append->record + 4) - (sector >= append->first);
}

static int
scan_log(struct xfs_mount *xm, struct log_end *end, unsigned char *buf,
    int find_header, const struct log_append *skip_body)
{
        uint64_t base = xm->log_start * (XFS_BLOCK_SIZE / xm->dev->bd_secsize);
        uint64_t bytes = (uint64_t)xm->log_blocks * XFS_BLOCK_SIZE;
        uint32_t cycle = 0;

        for (uint64_t pos = 0; pos < bytes; pos += LOG_CHUNK) {
                size_t n = bytes - pos < LOG_CHUNK ?
                    (size_t)(bytes - pos) : LOG_CHUNK;
                int error = blkdev_read(xm->dev, base + pos / xm->dev->bd_secsize,
                    buf, n / xm->dev->bd_secsize);

                if (error != 0)
                        return error;
                for (size_t i = 0; i < n; i += XFS_LOG_BASIC) {
                        const unsigned char *p = buf + i;
                        uint32_t stamp = xfs_log_stamp(p);
                        int header = xfs_be32(p) == XFS_LOG_MAGIC;
                        if (skip_body != NULL) {
                                unsigned ss = xm->dev->bd_secsize;
                                uint64_t start = skip_body->first * ss;
                                uint64_t at = pos + i;
                                uint64_t distance = (at + bytes - start) % bytes;

                                if (distance >= ss && distance < skip_body->sectors * ss) {
                                        stamp = old_append_stamp(skip_body, at / ss);
                                        header = 0;
                                }
                        }
                        if (stamp >= XFS_LOG_MAGIC)
                                return EIO; /* cycle counter rollover */
                        if (pos + i == 0) {
                                cycle = stamp;
                                end->current = cycle;
                        }
                        if (!find_header &&
                            (cycle == 0 || stamp > cycle || stamp < cycle - 1))
                                return EIO;
                        if (!find_header && stamp == cycle) {
                                if (pos + i != 0 && pos + i != end->last + XFS_LOG_BASIC)
                                        return EIO;
                                end->last = pos + i;
                        }
                        /* A record can start in the previous cycle and end at the head. */
                        if (stamp == 0 || stamp < end->cycle)
                                continue;
                        if (header) {
                                end->cycle = stamp;
                                end->at = pos + i;
                                memcpy(end->header, p, XFS_LOG_BASIC);
                        }
                }
        }
        return 0;
}

static int
read_log_span(struct blkdev *dev, uint64_t base, uint64_t ring, uint64_t at,
    void *data, size_t sectors)
{
        size_t first = ring - at < sectors ? (size_t)(ring - at) : sectors;
        int error = blkdev_read(dev, base + at, data, first);

        if (error == 0 && first < sectors)
                error = blkdev_read(dev, base, (unsigned char *)data +
                    first * dev->bd_secsize, sectors - first);
        return error;
}

static int
read_log_end(struct xfs_mount *xm, struct xfs_log_record *rec, uint32_t *size,
    int *clean, int find_header, const struct log_append *skip_body)
{
        struct log_end end = { 0 };
        unsigned char *scratch;
        uint64_t log_bytes;
        unsigned char *record;
        size_t record_bytes;
        uint64_t frontier;
        int error;

        log_bytes = (uint64_t)xm->log_blocks * XFS_BLOCK_SIZE;
        if (log_bytes / XFS_LOG_BASIC > UINT32_MAX)
                return EIO;
        scratch = kmem_alloc(LOG_CHUNK, KM_SLEEP);
        error = scan_log(xm, &end, scratch, find_header, skip_body);

        if (error != 0)
                goto out;
        error = EIO;
        if (xfs_log_decode(end.header, xm->uuid, xm->sector_size,
                (uint32_t)(log_bytes / XFS_LOG_BASIC),
                (uint32_t)(end.at / XFS_LOG_BASIC), rec) != 0)
                goto out;

        record_bytes = (size_t)rec->disk_blocks * XFS_LOG_BASIC;
        frontier = end.last + XFS_LOG_BASIC;
        if (end.cycle != end.current)
                frontier += log_bytes;
        if (!find_header && end.at + record_bytes != frontier)
                goto out;
        record = kmem_alloc(record_bytes, KM_SLEEP);
        unsigned ss = xm->dev->bd_secsize;

        error = read_log_span(xm->dev, xm->log_start * XFS_BLOCK_SIZE / ss,
            log_bytes / ss, end.at / ss, record, record_bytes / ss);
        if (error == 0) {
                if (xfs_log_unpack(rec, record, record + rec->header_bytes,
                    (uint32_t)(log_bytes / XFS_LOG_BASIC)) != 0) {
                        error = EIO;
                } else {
                        *size = xfs_be32(end.header + 320);
                        *clean = rec->operations == 1 &&
                            xfs_log_unmount(record + rec->header_bytes,
                                rec->data_bytes, rec->format);
                }
        }
        kmem_free(record, record_bytes);
out:
        kmem_free(scratch, LOG_CHUNK);
        return error;
}

int
xfs_clean_log(struct xfs_mount *xm)
{
        struct xfs_log_record rec;
        uint32_t size;
        int clean, error;

        error = read_log_end(xm, &rec, &size, &clean, 0, NULL);
        return error != 0 ? error : clean ? 0 : EIO;
}

static int
prepare_clean_record(struct xfs_mount *xm, struct xfs_recovery *r,
    const struct xfs_log_record *last, uint32_t size)
{
        uint32_t ring;
        uint64_t head, tail, cycle, offset;
        int count;
        unsigned step = xm->dev->bd_secsize / XFS_LOG_BASIC;

        if (last->format != XFS_LOG_LINUX_LE)
                return EOPNOTSUPP;
        ring = xm->log_blocks * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        head = (last->lsn >> 32) * ring + (uint32_t)last->lsn + last->disk_blocks;
        tail = (last->tail >> 32) * ring + (uint32_t)last->tail;
        cycle = head / ring;
        offset = head % ring;
        if (cycle >= XFS_LOG_MAGIC || head - tail > ring)
                return EIO;
        count = xfs_log_encode_clean(r->marker, sizeof(r->marker), xm->uuid,
            xm->sector_size, ring, size, (cycle << 32) | offset, last->lsn);
        if (count < 0)
                return EIO;
        /* Until the new marker is durable the original active log is needed. */
        if ((uint64_t)count > ring - (head - tail))
                return ENOSPC;

        r->head = head;
        r->tail = tail;
        r->last_lsn = last->lsn;
        r->record_size = size;
        memcpy(r->uuid, xm->uuid, sizeof(r->uuid));
        r->blocks = xm->blocks * (XFS_BLOCK_SIZE / r->dev->bd_secsize);
        r->log_first = xm->log_start * (XFS_BLOCK_SIZE / r->dev->bd_secsize);
        r->log_sectors = ring / step;
        r->marker_first = offset / step;
        r->marker_sectors = (unsigned)count / step;
        r->log_sector_step = xm->sector_size / r->dev->bd_secsize;
        r->inode_size = xm->inode_size;
        r->inop_shift = xm->inop_shift;
        r->ag_shift = xm->ag_shift;
        r->dir_shift = xm->dir_shift;
        r->ftype = xm->ftype;
        r->ag_blocks = xm->agblocks;
        r->ag_count = xm->agcount;
        r->lazy_counts = xm->lazy_counts;
        return 0;
}

static int
check_unpublished_body(const struct xfs_recovery *r, const struct log_append *append,
    int allow_unwritten)
{
        unsigned ss = r->dev->bd_secsize;
        unsigned char *sector;
        unsigned written = 0;
        int error = EIO;

        if (append->sectors < 2)
                return EIO;
        sector = kmem_alloc(ss, KM_SLEEP);
        for (size_t i = 0; i < append->sectors; i++) {
                uint64_t at = (append->first + i) % r->log_sectors;
                uint32_t old = old_append_stamp(append, at);

                error = blkdev_read(r->dev, r->log_first + at, sector, 1);
                if (error != 0)
                        break;
                if (i != 0 && memcmp(sector, append->record + i * ss, ss) == 0) {
                        written++;
                        continue;
                }
                if (i != 0 && !allow_unwritten) {
                        error = EIO;
                        break;
                }
                /* A sector that was never published still carries the old cycle. */
                for (unsigned j = 0; j < ss; j += XFS_LOG_BASIC)
                        if (xfs_log_stamp(sector + j) != old) {
                                error = EIO;
                                break;
                        }
                if (error != 0)
                        break;
        }
        kmem_free(sector, ss);
        return error != 0 ? error : written != 0 ? 0 : EIO;
}

static int
reserve_clean_record(struct xfs_mount *xm, struct xfs_recovery *r)
{
        struct xfs_log_record last, intact;
        uint32_t size;
        int clean, error;

        error = read_log_end(xm, &last, &size, &clean, 0, NULL);
        if (error == 0)
                return clean ? EALREADY : prepare_clean_record(xm, r, &last, size);
        if (error != EIO)
                return error;

        /*
         * The body can be durable before the header is published. Accept
         * only the exact body that this head and volume would have produced.
         * Then revalidate the original frontier with those free slots masked.
         */
        if (read_log_end(xm, &last, &size, &clean, 1, NULL) != 0 || clean ||
            prepare_clean_record(xm, r, &last, size) != 0)
                return EIO;
        const struct log_append append = { r->marker_first, r->marker_sectors, r->marker };

        if (check_unpublished_body(r, &append, 0) != 0 ||
            read_log_end(xm, &intact, &size, &clean, 0, &append) != 0 ||
            intact.lsn != last.lsn || clean)
                return EIO;
        return 0;
}

static int
claim_recovery(struct xfs_mount *xm, struct xfs_recovery **out)
{
        struct blkdev *dev = xm->dev;
        struct xfs_recovery *r;
        int error;

        *out = NULL;
        if (dev->bd_readonly)
                return EROFS;
        if ((error = blkdev_claim(dev, BLKDEV_EXCLUSIVE)) != 0)
                return error;
        r = kmem_zalloc(sizeof(*r), KM_SLEEP);
        r->dev = dev;
        /* The superblock probe is the only cached I/O in this path. */
        error = xfs_super(xm);
        binval(dev);
        if (error != 0) {
                xfs_recovery_end(r);
                return error;
        }
        *out = r;
        return 0;
}

int
xfs_recovery_begin(struct xfs_mount *xm, struct xfs_recovery **out)
{
        struct xfs_recovery *r;
        int error = claim_recovery(xm, &r);

        *out = NULL;
        if (error != 0)
                return error;
        error = reserve_clean_record(xm, r);
        if (error != 0) {
                xfs_recovery_end(r);
                return error;
        }
        *out = r;
        return 0;
}

void
xfs_recovery_end(struct xfs_recovery *r)
{
        blkdev_unclaim(r->dev, BLKDEV_EXCLUSIVE);
        kmem_free(r, sizeof(*r));
}

#define LOG_TX_BUCKETS 64

struct log_tx {
        struct log_tx *next;
        struct xfs_log_region *first, **append, *fragment;
        uint32_t tid, promised, regions, remaining;
        int header;
};

static void
free_log_tx(struct log_tx *tx)
{
        while (tx->first != NULL) {
                struct xfs_log_region *region = tx->first;

                tx->first = region->next;
                kmem_free(region, sizeof(*region) + region->capacity);
        }
        if (tx->fragment != NULL)
                kmem_free(tx->fragment, sizeof(*tx->fragment) + tx->fragment->capacity);
        kmem_free(tx, sizeof(*tx));
}

static int
append_fragment(struct log_tx *tx, const struct xfs_log_op *op)
{
        struct xfs_log_region *r = tx->fragment;
        size_t length = r != NULL ? r->length : 0;

        if (op->length == 0 || op->length > SIZE_MAX - sizeof(*r) - length)
                return EIO;
        size_t needed = length + op->length;

        if (r == NULL || needed > r->capacity) {
                size_t capacity = needed;
                struct xfs_log_region *grown;

                if (r != NULL && r->capacity <= (SIZE_MAX - sizeof(*r)) / 2 &&
                    r->capacity * 2 > capacity)
                        capacity = r->capacity * 2;
                grown = kmem_alloc(sizeof(*r) + capacity, KM_NOSLEEP);
                if (grown == NULL)
                        return ENOMEM;
                grown->next = NULL;
                grown->capacity = capacity;
                if (r != NULL) {
                        memcpy(grown->bytes, r->bytes, length);
                        kmem_free(r, sizeof(*r) + r->capacity);
                }
                tx->fragment = r = grown;
        }
        memcpy(r->bytes + length, op->data, op->length);
        r->length = needed;
        return 0;
}

static int
finish_log_region(struct log_tx *tx)
{
        struct xfs_log_region *r = tx->fragment;

        if (!tx->header) {
                if (r->length != 16 || xfs_le32(r->bytes) != XFS_TRANS_MAGIC ||
                    xfs_le32(r->bytes + 4) != XFS_CHECKPOINT)
                        return EIO;
                tx->promised = xfs_le32(r->bytes + 12);
                tx->header = 1;
                kmem_free(r, sizeof(*r) + r->capacity);
        } else {
                if (tx->regions == tx->promised)
                        return EIO;
                tx->regions++;
                if (tx->remaining != 0) {
                        tx->remaining--;
                } else {
                        unsigned vectors = r->length >= 4 ? xfs_le16(r->bytes + 2) : 0;

                        if (vectors == 0 || vectors - 1 > tx->promised - tx->regions)
                                return EIO;
                        tx->remaining = vectors - 1;
                }
                *tx->append = r;
                tx->append = &r->next;
        }
        tx->fragment = NULL;
        return 0;
}

static int
log_transaction_op(struct log_tx **table, const struct xfs_log_op *op,
    xfs_recovery_checkpoint_fn visit, void *arg)
{
        struct log_tx **link = &table[op->tid % LOG_TX_BUCKETS], *tx;
        int error;

        if (op->client != XFS_LOG_TRANS)
                return EIO;
        while (*link != NULL && (*link)->tid != op->tid)
                link = &(*link)->next;
        tx = *link;
        if (op->flags == XFS_LOG_START) {
                if (tx != NULL || op->length != 0)
                        return EIO;
                tx = kmem_zalloc(sizeof(*tx), KM_NOSLEEP);
                if (tx == NULL)
                        return ENOMEM;
                tx->tid = op->tid;
                tx->append = &tx->first;
                *link = tx;
                return 0;
        }
        if (tx == NULL)
                return EIO;
        if (op->flags == XFS_LOG_COMMIT) {
                if (op->length != 0 || tx->fragment != NULL || !tx->header ||
                    tx->regions != tx->promised || tx->remaining != 0)
                        return EIO;
                error = visit(arg, tx->tid, tx->first);
                *link = tx->next;
                free_log_tx(tx);
                return error;
        }
        switch (op->flags) {
        case 0:
        case XFS_LOG_CONTINUE:
                if (tx->fragment != NULL)
                        return EIO;
                break;
        case XFS_LOG_RESUME | XFS_LOG_CONTINUE:
        case XFS_LOG_RESUME | XFS_LOG_END:
                if (tx->fragment == NULL)
                        return EIO;
                break;
        default:
                return EIO;
        }
        error = append_fragment(tx, op);
        if (error == 0 && !(op->flags & XFS_LOG_CONTINUE))
                error = finish_log_region(tx);
        return error;
}

static uint32_t
unused_tid(struct log_tx **table)
{
        /* Committed IDs can be reused. A new START must not alias a live one. */
        for (uint32_t tid = 1;; tid++) {
                struct log_tx *tx = table[tid % LOG_TX_BUCKETS];

                while (tx != NULL && tx->tid != tid)
                        tx = tx->next;
                if (tx == NULL)
                        return tid;
        }
}

int
xfs_recovery_walk(struct xfs_recovery *r, xfs_recovery_checkpoint_fn visit,
    void *arg)
{
        struct log_tx *table[LOG_TX_BUCKETS] = { 0 };
        unsigned ss = r->dev->bd_secsize, step = ss / XFS_LOG_BASIC;
        uint32_t ring = (uint32_t)(r->log_sectors * step), previous = UINT32_MAX;
        unsigned alignment = r->log_sector_step * ss;
        size_t capacity = (XFS_LOG_MAXHDR + XFS_LOG_MAXDATA + alignment - 1) &
            ~(size_t)(alignment - 1);
        unsigned char *buffer;
        int error = 0;

        if (r->attempted)
                return EALREADY;
        r->walked = 0;
        if (visit == NULL)
                return EINVAL;
        buffer = kmem_alloc(capacity, KM_NOSLEEP);
        if (buffer == NULL)
                return ENOMEM;
        for (uint64_t at = r->tail; at < r->head && error == 0;) {
                struct xfs_log_record rec;
                uint32_t block = (uint32_t)(at % ring);
                size_t cursor = 0;

                error = blkdev_read(r->dev, r->log_first + block / step, buffer, 1);
                if (error != 0)
                        break;
                if (xfs_log_decode(buffer, r->uuid, alignment, ring, block, &rec) != 0 ||
                    rec.lsn != (at / ring << 32 | block) || rec.disk_blocks > r->head - at ||
                    (previous != UINT32_MAX && rec.previous != previous) ||
                    (size_t)rec.disk_blocks * XFS_LOG_BASIC > capacity) {
                        error = EIO;
                        break;
                }
                if (rec.format != XFS_LOG_LINUX_LE) {
                        error = EOPNOTSUPP;
                        break;
                }
                error = read_log_span(r->dev, r->log_first, r->log_sectors,
                    block / step, buffer, rec.disk_blocks / step);
                if (error != 0)
                        break;
                unsigned char *data = buffer + rec.header_bytes;

                if (xfs_log_unpack(&rec, buffer, data, ring) != 0) {
                        error = EIO;
                        break;
                }
                for (uint32_t i = 0; i < rec.operations && error == 0; i++) {
                        struct xfs_log_op op;

                        if (xfs_log_next(data, rec.data_bytes, &cursor, &op) != 0)
                                error = EIO;
                        else
                                error = log_transaction_op(table, &op, visit, arg);
                }
                previous = block;
                at += rec.disk_blocks;
        }
        if (error == 0)
                r->checkpoint_tid = unused_tid(table);
        for (unsigned i = 0; i < LOG_TX_BUCKETS; i++) {
                while (table[i] != NULL) {
                        struct log_tx *tx = table[i];

                        table[i] = tx->next;
                        free_log_tx(tx);
                }
        }
        kmem_free(buffer, capacity);
        r->walked = error == 0;
        return error;
}

static int
publish_log_record(const struct xfs_recovery *r, uint64_t start,
    const unsigned char *record, size_t sectors)
{
        struct blkdev *dev = r->dev;
        unsigned ss = dev->bd_secsize;
        size_t left = sectors - 1;
        int error;

        /* Keep the header out of the device until the body is durable. */
        if (left != 0) {
                uint64_t offset = (start + 1) % r->log_sectors;
                size_t first = r->log_sectors - offset < left ?
                    (size_t)(r->log_sectors - offset) : left;

                error = blkdev_write(dev, r->log_first + offset, record + ss, first);
                if (error == 0 && first < left)
                        error = blkdev_write(dev, r->log_first,
                            record + (1 + first) * ss, left - first);
                if (error != 0 || (error = blkdev_flush(dev)) != 0)
                        return error;
        }
        error = blkdev_write(dev, r->log_first + start, record, 1);
        return error == 0 ? blkdev_flush(dev) : error;
}

#define CHECKPOINT_CAPACITY (XFS_LOG_MAXHDR + XFS_LOG_MAXDATA + XFS_BLOCK_SIZE)
#define CLEAN_CAPACITY (XFS_LOG_MAXHDR + XFS_BLOCK_SIZE)

struct prepared_checkpoint {
        unsigned char *record;
        uint64_t lsn;
        struct xfs_log_recovery_records encoded;
};

static int
prepare_checkpoint(const struct xfs_recovery *r, uint64_t head, uint64_t previous,
    const struct xfs_log_vector *vectors, size_t count, struct prepared_checkpoint *p)
{
        const unsigned ss = r->dev->bd_secsize, step = ss / XFS_LOG_BASIC;
        const uint32_t ring = (uint32_t)(r->log_sectors * step);
        const struct xfs_log_emit emit = {
                .uuid = r->uuid,
                .lsn = (head / ring << 32) | (head % ring),
                .tail = (r->tail / ring << 32) | (r->tail % ring),
                .previous = previous,
                .ring_blocks = ring,
                .size = r->record_size,
                .alignment = r->log_sector_step * ss
        };
        int error;

        p->record = kmem_alloc(CHECKPOINT_CAPACITY + CLEAN_CAPACITY, KM_NOSLEEP);
        if (p->record == NULL)
                return ENOMEM;
        error = xfs_log_encode_recovery(p->record, CHECKPOINT_CAPACITY,
            p->record + CHECKPOINT_CAPACITY, CLEAN_CAPACITY, &emit,
            r->checkpoint_tid, vectors, count, &p->encoded);
        p->lsn = emit.lsn;
        if (error != 0) {
                kmem_free(p->record, CHECKPOINT_CAPACITY + CLEAN_CAPACITY);
                return error == XFS_LOG_RESERVE_NOSPC ? ENOSPC : EINVAL;
        }
        return 0;
}

int
xfs_recovery_check_followup(struct xfs_recovery *r, const struct xfs_log_vector *first,
    size_t nfirst, const struct xfs_log_vector *next, size_t nnext)
{
        struct prepared_checkpoint p;
        int error = prepare_checkpoint(r, r->head, r->last_lsn, first, nfirst, &p);

        if (error != 0)
                return error;
        uint64_t head = r->head + p.encoded.checkpoint_blocks;
        uint64_t previous = p.lsn;

        kmem_free(p.record, CHECKPOINT_CAPACITY + CLEAN_CAPACITY);
        error = prepare_checkpoint(r, head, previous, next, nnext, &p);
        if (error == 0)
                kmem_free(p.record, CHECKPOINT_CAPACITY + CLEAN_CAPACITY);
        return error;
}

static int
publish_checkpoint(struct xfs_recovery *r, const struct prepared_checkpoint *p)
{
        const unsigned ss = r->dev->bd_secsize, step = ss / XFS_LOG_BASIC;
        int error;

        /* Once I/O starts, a failed attempt requires reopening the log. */
        r->walked = 0;
        r->attempted = 1;
        error = blkdev_flush(r->dev);
        if (error == 0)
                error = publish_log_record(r, r->marker_first, p->record,
                    p->encoded.checkpoint_blocks / step);
        if (error == 0) {
                r->head += p->encoded.checkpoint_blocks;
                r->last_lsn = p->lsn;
                r->marker_first = (uint32_t)p->encoded.clean_lsn / step;
                r->marker_sectors = p->encoded.clean_blocks / step;
                memcpy(r->marker, p->record + CHECKPOINT_CAPACITY, r->marker_sectors * ss);
                r->needs_staging = 1;
                r->counts_staged = 0;
                r->attempted = 0;
        }
        return error;
}

int
xfs_recovery_publish_checkpoint(struct xfs_recovery *r,
    const struct xfs_log_vector *vectors, size_t count)
{
        struct prepared_checkpoint p;
        int error;

        if (r->attempted)
                return EALREADY;
        if (!r->walked || r->needs_staging || r->tentative)
                return EINVAL;
        error = prepare_checkpoint(r, r->head, r->last_lsn, vectors, count, &p);
        if (error != 0)
                return error;
        error = publish_checkpoint(r, &p);
        kmem_free(p.record, CHECKPOINT_CAPACITY + CLEAN_CAPACITY);
        return error;
}

int
xfs_recovery_resume_checkpoint(struct xfs_mount *xm, xfs_recovery_rebuild_fn rebuild,
    void *arg, struct xfs_recovery **out)
{
        struct xfs_recovery *r;
        struct xfs_log_record last, intact;
        struct prepared_checkpoint p;
        const struct xfs_log_vector *vectors = NULL;
        size_t count = 0;
        uint32_t size;
        int clean, error;

        *out = NULL;
        if (rebuild == NULL)
                return EINVAL;
        error = claim_recovery(xm, &r);
        if (error != 0)
                return error;
        error = reserve_clean_record(xm, r);
        if (error != EIO) {
                if (error == 0)
                        error = EALREADY;
                goto fail;
        }
        error = read_log_end(xm, &last, &size, &clean, 1, NULL);
        if (error != 0 || clean) {
                error = EIO;
                goto fail;
        }
        error = prepare_clean_record(xm, r, &last, size);
        if (error != 0)
                goto fail;

        /* The candidate is readable for planning, but is not yet trusted. */
        r->tentative = 1;
        error = rebuild(r, arg, &vectors, &count);
        if (error != 0)
                goto fail;
        if (!r->walked) {
                error = EINVAL;
                goto fail;
        }
        error = prepare_checkpoint(r, r->head, r->last_lsn, vectors, count, &p);
        if (error != 0)
                goto fail;
        const struct log_append append = { r->marker_first,
            p.encoded.checkpoint_blocks / (r->dev->bd_secsize / XFS_LOG_BASIC), p.record };

        error = check_unpublished_body(r, &append, 1);
        if (error == 0) {
                error = read_log_end(xm, &intact, &size, &clean, 0, &append);
                if (error == 0 && (intact.lsn != last.lsn || clean))
                        error = EIO;
        }
        if (error == 0) {
                r->tentative = 0;
                error = publish_checkpoint(r, &p);
        }
        kmem_free(p.record, CHECKPOINT_CAPACITY + CLEAN_CAPACITY);
        if (error != 0)
                goto fail;
        *out = r;
        return 0;

fail:
        xfs_recovery_end(r);
        return error;
}

int
xfs_recovery_write(struct xfs_recovery *r, const struct xfs_recovery_write *map,
    size_t count)
{
        uint64_t previous = 0, log_end = r->log_first + r->log_sectors;
        int error;

        if (r->attempted)
                return EALREADY;
        if (!r->walked || r->needs_staging || r->tentative || r->pending_deferred ||
            r->pending_orphans || (r->lazy_counts && !r->counts_staged) ||
            (count != 0 && map == NULL))
                return EINVAL;
        for (size_t i = 0; i < count; i++) {
                const struct xfs_recovery_write *w = &map[i];

                if (w->data == NULL || w->sectors == 0 || w->sector < previous ||
                    w->sector >= r->blocks || w->sectors > r->blocks - w->sector ||
                    w->sector % r->log_sector_step ||
                    w->sectors % r->log_sector_step ||
                    (w->sector < log_end && w->sector + w->sectors > r->log_first))
                        return EINVAL;
                previous = w->sector + w->sectors;
        }
        r->attempted = 1;
        /* Fail before touching the image on devices without a working flush. */
        if ((error = blkdev_flush(r->dev)) != 0)
                return error;
        for (size_t i = 0; i < count; i++) {
                if ((error = blkdev_write(r->dev, map[i].sector, map[i].data,
                    map[i].sectors)) != 0)
                        return error;
        }
        if ((error = blkdev_flush(r->dev)) != 0)
                return error;
        return publish_log_record(r, r->marker_first, r->marker, r->marker_sectors);
}
