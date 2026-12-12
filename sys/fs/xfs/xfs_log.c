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
        uint64_t frontier;              /* end of the last record, unwrapped */
        uint32_t head, lap;             /* the tolerant scan's head and its lap */
        uint32_t strays;                /* blocks from the head to past the last stray */
        unsigned char header[XFS_LOG_BASIC];
};

/* How read_log_end finds the last record. */
#define LOG_STRICT      0       /* every stamp in order */
#define LOG_FIND_HEADER 1       /* the last header, whatever follows it */
#define LOG_TOLERANT    2       /* allow an unpublished body past the head */
#define LOG_CLEAR       3       /* tolerant, then restamp what lies past the head */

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
        end->frontier = end->last + XFS_LOG_BASIC + (end->cycle != end->current ? bytes : 0);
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

/*
 * A writer flushes a record's body before it writes the header sector, so
 * a crash between the two leaves sectors stamped with the new cycle just
 * past the head while the header's slot keeps the old stamp. That body was
 * never published. The tolerant scan accepts such sectors within one
 * record's span of the head; anything else out of place still fails.
 */
#define LOG_UNPUBLISHED ((XFS_LOG_MAXHDR + XFS_LOG_MAXDATA) / XFS_LOG_BASIC)
#define LOG_RUNS        (2 * LOG_UNPUBLISHED + 4)

/* A run of journal blocks that carry the same cycle stamp. */
struct log_run {
        uint32_t start, stamp;
};

/*
 * Whether a head at the start of runs[h] explains every stamp. Blocks from
 * the head to the end of the ring keep the previous lap's stamp and blocks
 * before it carry the head's lap. Within window blocks after the head,
 * but not at it, a block may instead carry the stamp it will be published
 * with.
 */
static int
head_fits(const struct log_run *runs, unsigned count, unsigned h, uint32_t ring,
    uint32_t window)
{
        uint32_t head = runs[h].start, lap = runs[h].stamp + 1;

        for (unsigned i = 0; i < count; i++) {
                uint32_t first = runs[i].start;
                uint32_t last = (i + 1 < count ? runs[i + 1].start : ring) - 1;
                uint32_t old = first >= head ? lap - 1 : lap;
                uint32_t distance = first >= head ? first - head : first + ring - head;

                if (runs[i].stamp == old)
                        continue;
                if (runs[i].stamp != old + 1 || distance == 0 ||
                    distance + (last - first) >= window)
                        return 0;
        }
        return 1;
}

static int
scan_unpublished(struct xfs_mount *xm, struct log_end *end, unsigned char *buf)
{
        const unsigned ss = xm->dev->bd_secsize, step = ss / XFS_LOG_BASIC;
        const uint64_t base = xm->log_start * (XFS_BLOCK_SIZE / ss);
        const uint64_t bytes = (uint64_t)xm->log_blocks * XFS_BLOCK_SIZE;
        const uint32_t ring = (uint32_t)(bytes / XFS_LOG_BASIC);
        uint32_t window = LOG_UNPUBLISHED < ring / 2 ? LOG_UNPUBLISHED : ring / 2;
        struct log_run *runs = kmem_alloc(LOG_RUNS * sizeof(*runs), KM_SLEEP);
        unsigned char *span = NULL;
        unsigned count = 0, found = 0, h = 0;
        uint32_t head, lap;
        int error = 0;

        window -= window % step;
        for (uint64_t pos = 0; pos < bytes && error == 0; pos += LOG_CHUNK) {
                size_t n = bytes - pos < LOG_CHUNK ? (size_t)(bytes - pos) : LOG_CHUNK;

                error = blkdev_read(xm->dev, base + pos / ss, buf, n / ss);
                for (size_t i = 0; i < n && error == 0; i += XFS_LOG_BASIC) {
                        uint32_t stamp = xfs_log_stamp(buf + i);

                        if (stamp >= XFS_LOG_MAGIC) {
                                error = EIO; /* cycle counter rollover */
                        } else if (count == 0 || stamp != runs[count - 1].stamp) {
                                if (count == LOG_RUNS)
                                        error = EIO;
                                else
                                        runs[count++] = (struct log_run){
                                                (uint32_t)((pos + i) / XFS_LOG_BASIC), stamp };
                        }
                }
        }
        for (unsigned i = 0; i < count && error == 0; i++) {
                if (head_fits(runs, count, i, ring, window)) {
                        found++;
                        h = i;
                }
        }
        if (error == 0 && (found != 1 || window == 0 || runs[h].start % step != 0))
                error = EIO;
        if (error != 0)
                goto out;
        head = runs[h].start;
        lap = runs[h].stamp + 1;
        end->head = head;
        end->lap = lap;
        end->strays = 0;
        for (unsigned i = 0; i < count; i++) {
                uint32_t first = runs[i].start;
                uint32_t last = (i + 1 < count ? runs[i + 1].start : ring) - 1;
                uint32_t distance = first >= head ? first - head : first + ring - head;

                if (runs[i].stamp == (first >= head ? lap : lap + 1) &&
                    distance + (last - first) + 1 > end->strays)
                        end->strays = distance + (last - first) + 1;
        }

        /* The last record ends at the head, so its header lies within a span. */
        span = kmem_alloc((size_t)window * XFS_LOG_BASIC, KM_SLEEP);
        error = read_log_span(xm->dev, base, ring / step,
            ((uint64_t)head + ring - window) % ring / step, span, window / step);
        if (error != 0)
                goto out;
        error = EIO;
        for (uint32_t k = window; k-- > 0;) {
                const unsigned char *p = span + (size_t)k * XFS_LOG_BASIC;
                uint32_t at = (uint32_t)(((uint64_t)head + ring - window + k) % ring);

                if (xfs_be32(p) != XFS_LOG_MAGIC ||
                    xfs_be32(p + 4) != (at < head ? lap : lap - 1))
                        continue;
                end->cycle = xfs_be32(p + 4);
                end->at = (uint64_t)at * XFS_LOG_BASIC;
                end->frontier = (uint64_t)head * XFS_LOG_BASIC + (at < head ? 0 : bytes);
                memcpy(end->header, p, XFS_LOG_BASIC);
                error = 0;
                break;
        }
out:
        if (span != NULL)
                kmem_free(span, (size_t)window * XFS_LOG_BASIC);
        kmem_free(runs, LOG_RUNS * sizeof(*runs));
        return error;
}

/*
 * Restamp the unpublished sectors past a tolerant head with the cycle that
 * a never-written block there carries, and flush, before anything else is
 * written. Otherwise a record written at the head could leave them just
 * past its end, where they would read as part of the ring's newest lap.
 * The sectors hold nothing that recovery needs: the newest record ends at
 * the head and is its own tail.
 */
static int
clear_unpublished(struct xfs_mount *xm, const struct log_end *end)
{
        const unsigned ss = xm->dev->bd_secsize, step = ss / XFS_LOG_BASIC;
        const uint64_t base = xm->log_start * (XFS_BLOCK_SIZE / ss);
        const uint32_t ring = (uint32_t)((uint64_t)xm->log_blocks * XFS_BLOCK_SIZE /
            XFS_LOG_BASIC), ring_sectors = ring / step;
        const uint32_t sectors = (end->strays + step - 1) / step;
        const size_t bytes = (size_t)sectors * ss;
        unsigned char *buf;
        int error = 0;

        if (end->strays == 0)
                return 0;
        buf = kmem_zalloc(bytes, KM_SLEEP);
        for (uint32_t i = 0; i < sectors * step; i++) {
                uint32_t at = (end->head + i) % ring;
                uint32_t stamp = at >= end->head ? end->lap - 1 : end->lap;
                unsigned char *p = buf + (size_t)i * XFS_LOG_BASIC;

                p[0] = (unsigned char)(stamp >> 24);
                p[1] = (unsigned char)(stamp >> 16);
                p[2] = (unsigned char)(stamp >> 8);
                p[3] = (unsigned char)stamp;
        }
        for (uint32_t done = 0; done < sectors && error == 0;) {
                uint32_t at = (end->head / step + done) % ring_sectors;
                uint32_t n = ring_sectors - at < sectors - done ? ring_sectors - at :
                    sectors - done;

                error = blkdev_write(xm->dev, base + at, buf + (size_t)done * ss, n);
                done += n;
        }
        if (error == 0)
                error = blkdev_flush(xm->dev);
        kmem_free(buf, bytes);
        return error;
}

static int
read_log_end(struct xfs_mount *xm, struct xfs_log_record *rec, uint32_t *size,
    int *clean, int mode, const struct log_append *skip_body)
{
        struct log_end end = { 0 };
        unsigned char *scratch;
        uint64_t log_bytes;
        unsigned char *record;
        size_t record_bytes;
        int error;

        log_bytes = (uint64_t)xm->log_blocks * XFS_BLOCK_SIZE;
        if (log_bytes / XFS_LOG_BASIC > UINT32_MAX)
                return EIO;
        scratch = kmem_alloc(LOG_CHUNK, KM_SLEEP);
        if (mode >= LOG_TOLERANT)
                error = scan_unpublished(xm, &end, scratch);
        else
                error = scan_log(xm, &end, scratch, mode == LOG_FIND_HEADER, skip_body);

        if (error != 0)
                goto out;
        error = EIO;
        if (xfs_log_decode(end.header, xm->uuid, xm->sector_size,
                (uint32_t)(log_bytes / XFS_LOG_BASIC),
                (uint32_t)(end.at / XFS_LOG_BASIC), rec) != 0)
                goto out;

        if (xm->native != (rec->format == XFS_LOG_BELKA_LE)) {
                error = EOPNOTSUPP;
                goto out;
        }

        record_bytes = (size_t)rec->disk_blocks * XFS_LOG_BASIC;
        if (mode != LOG_FIND_HEADER && end.at + record_bytes != end.frontier)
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
        if (error == 0 && mode == LOG_CLEAR)
                error = clear_unpublished(xm, &end);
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

        /* A crash before a record header was written leaves the journal clean. */
        error = read_log_end(xm, &rec, &size, &clean, LOG_TOLERANT, NULL);
        return error != 0 ? error : clean ? 0 : EIO;
}

static uint32_t
write_format(const struct xfs_mount *xm)
{
        return xm->native ? XFS_LOG_BELKA_LE : XFS_LOG_LINUX_LE;
}

static int
prepare_clean_record(struct xfs_mount *xm, struct xfs_recovery *r,
    const struct xfs_log_record *last, uint32_t size)
{
        uint32_t ring;
        uint64_t head, tail, cycle, offset;
        int count;
        unsigned step = xm->dev->bd_secsize / XFS_LOG_BASIC;

        if (last->format != write_format(xm))
                return EOPNOTSUPP;
        ring = xm->log_blocks * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        head = (last->lsn >> 32) * ring + (uint32_t)last->lsn + last->disk_blocks;
        tail = (last->tail >> 32) * ring + (uint32_t)last->tail;
        cycle = head / ring;
        offset = head % ring;
        if (cycle >= XFS_LOG_MAGIC || head - tail > ring)
                return EIO;
        count = xfs_log_encode_clean_format(r->marker, sizeof(r->marker), xm->uuid,
            xm->sector_size, ring, size, (cycle << 32) | offset, last->lsn, last->format);
        if (count < 0)
                return EIO;
        /* Until the new marker is durable the original active log is needed. */
        if ((uint64_t)count > ring - (head - tail))
                return ENOSPC;

        r->head = head;
        r->tail = tail;
        r->last_lsn = last->lsn;
        r->record_size = size;
        r->format = last->format;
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
reserve_clean_record(struct xfs_mount *xm, struct xfs_recovery *r, int mode)
{
        struct xfs_log_record last, intact;
        uint32_t size;
        int clean, error;

        error = read_log_end(xm, &last, &size, &clean, mode, NULL);
        if (error == 0)
                return clean ? EALREADY : prepare_clean_record(xm, r, &last, size);
        if (error != EIO || mode >= LOG_TOLERANT)
                return error;

        /*
         * The body can be durable before the header is published. Accept
         * only the exact body that this head and volume would have produced.
         * Then revalidate the original frontier with those free slots masked.
         */
        if (read_log_end(xm, &last, &size, &clean, LOG_FIND_HEADER, NULL) != 0 || clean ||
            prepare_clean_record(xm, r, &last, size) != 0)
                return EIO;
        const struct log_append append = { r->marker_first, r->marker_sectors, r->marker };

        if (check_unpublished_body(r, &append, 0) != 0 ||
            read_log_end(xm, &intact, &size, &clean, LOG_STRICT, &append) != 0 ||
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

static int
begin_recovery(struct xfs_mount *xm, struct xfs_recovery **out, int mode)
{
        struct xfs_recovery *r;
        int error = claim_recovery(xm, &r);

        *out = NULL;
        if (error != 0)
                return error;
        error = reserve_clean_record(xm, r, mode);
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
        return begin_recovery(xm, out, LOG_STRICT);
}

int
xfs_recovery_begin_unpublished(struct xfs_mount *xm, struct xfs_recovery **out)
{
        return begin_recovery(xm, out, LOG_CLEAR);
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
                if (rec.format != r->format) {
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

/*
 * Write a record of sectors at start in a ring of ring_sectors beginning
 * at device sector first.
 */
static int
write_log_record(struct blkdev *dev, uint64_t first_sector, uint64_t ring_sectors,
    uint64_t start, const unsigned char *record, size_t sectors, int order_data)
{
        unsigned ss = dev->bd_secsize;
        size_t left = sectors - 1;
        int error;

        /* Keep the header out of the device until the body is durable. */
        if (left != 0) {
                uint64_t offset = (start + 1) % ring_sectors;
                size_t first = ring_sectors - offset < left ?
                    (size_t)(ring_sectors - offset) : left;

                error = blkdev_write(dev, first_sector + offset, record + ss, first);
                if (error == 0 && first < left)
                        error = blkdev_write(dev, first_sector,
                            record + (1 + first) * ss, left - first);
                if (error != 0)
                        return error;
        }
        /* A single-sector record still needs to order prior data writes. */
        if ((left != 0 || order_data) && (error = blkdev_flush(dev)) != 0)
                return error;
        error = blkdev_write(dev, first_sector + start, record, 1);
        return error == 0 ? blkdev_flush(dev) : error;
}

static int
publish_log_record(const struct xfs_recovery *r, uint64_t start,
    const unsigned char *record, size_t sectors)
{
        return write_log_record(r->dev, r->log_first, r->log_sectors, start, record,
            sectors, 0);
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
                .format = r->format,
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
        error = reserve_clean_record(xm, r, LOG_STRICT);
        if (error != EIO) {
                if (error == 0)
                        error = EALREADY;
                goto fail;
        }
        error = read_log_end(xm, &last, &size, &clean, LOG_FIND_HEADER, NULL);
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
                error = read_log_end(xm, &intact, &size, &clean, LOG_STRICT, &append);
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

/*
 * The journal of a writable mount (Stage 3). Each commit appends one
 * checkpoint whose tail is its own address: the caller writes the home
 * metadata and flushes it before the next commit, so no older record is
 * needed for recovery. The newest record stays intact while the next is
 * appended, because a crash in between replays it again.
 */
int
xfs_log_open(struct xfs_mount *xm)
{
        return xfs_log_open_min(xm, 0);
}

int
xfs_log_open_min(struct xfs_mount *xm, unsigned minimum)
{
        struct xfs_live_log *log;
        struct xfs_log_record last;
        const unsigned ss = xm->dev->bd_secsize, step = ss / XFS_LOG_BASIC;
        uint32_t size, ring = xm->log_blocks * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        uint64_t head;
        int clean, error;

        error = read_log_end(xm, &last, &size, &clean, LOG_TOLERANT, NULL);
        if (error != 0)
                return error;
        if (!clean)
                return EIO;
        if (last.format != write_format(xm) || size < minimum)
                return EOPNOTSUPP;
        head = (last.lsn >> 32) * ring + (uint32_t)last.lsn + last.disk_blocks;
        if (head / ring >= XFS_LOG_MAGIC - 1 || head % (xm->sector_size / XFS_LOG_BASIC))
                return EOPNOTSUPP;
        /* Clear what a crash left past the head; every commit needs a flush. */
        if ((error = read_log_end(xm, &last, &size, &clean, LOG_CLEAR, NULL)) != 0 ||
            (error = blkdev_flush(xm->dev)) != 0)
                return error;
        log = kmem_zalloc(sizeof(*log), KM_SLEEP);
        log->record = kmem_alloc(CHECKPOINT_CAPACITY, KM_SLEEP);
        mutex_init(&log->lock, "xfs log");
        mutex_init(&log->rename, "xfs rename");
        log->head = head;
        log->last_lsn = last.lsn;
        log->last_blocks = last.disk_blocks;
        log->log_first = xm->log_start * (XFS_BLOCK_SIZE / ss);
        log->log_sectors = ring / step;
        log->ring = ring;
        log->record_size = size;
        log->alignment = xm->sector_size;
        /* Tids only need to differ from those of the newest record. */
        log->tid = (uint32_t)last.lsn ^ 0x42454c4bu;
        xm->log = log;
        return 0;
}

static int
append_live(struct xfs_mount *xm, int count, int order_data)
{
        struct xfs_live_log *log = xm->log;
        const unsigned step = xm->dev->bd_secsize / XFS_LOG_BASIC;
        int error;

        if (count < 0)
                return EINVAL;
        if ((uint64_t)count + log->last_blocks > log->ring)
                return ENOSPC;
        error = write_log_record(xm->dev, log->log_first, log->log_sectors,
            log->head % log->ring / step, log->record, (unsigned)count / step,
            order_data);
        if (error != 0) {
                log->failed = 1;
                return error;
        }
        log->last_lsn = (log->head / log->ring << 32) | (log->head % log->ring);
        log->last_blocks = (unsigned)count;
        log->head += (unsigned)count;
        return 0;
}

int
xfs_log_commit(struct xfs_mount *xm, const struct xfs_log_vector *vectors, size_t count,
    int order_data)
{
        struct xfs_live_log *log = xm->log;
        const uint64_t lsn = (log->head / log->ring << 32) | (log->head % log->ring);
        const struct xfs_log_emit emit = {
                .uuid = xm->uuid, .lsn = lsn, .tail = lsn, .previous = log->last_lsn,
                .ring_blocks = log->ring, .size = log->record_size, .format = write_format(xm),
                .alignment = log->alignment
        };

        if (!mutex_owned(&log->lock))
                panic("xfs_log_commit: log not locked");
        if (log->failed)
                return EIO;
        if (++log->tid == 0)
                log->tid = 1;
        return append_live(xm, xfs_log_encode_checkpoint(log->record, CHECKPOINT_CAPACITY,
            &emit, log->tid, vectors, count), order_data);
}

int
xfs_log_mark_clean(struct xfs_mount *xm)
{
        struct xfs_live_log *log = xm->log;
        const uint64_t head = (log->head / log->ring << 32) | (log->head % log->ring);

        if (log->failed)
                return EIO;
        return append_live(xm, xfs_log_encode_clean_format(log->record,
            CHECKPOINT_CAPACITY, xm->uuid, log->alignment, log->ring,
            log->record_size, head, log->last_lsn, write_format(xm)), 0);
}

int
xfs_log_close(struct xfs_mount *xm, int clean)
{
        struct xfs_live_log *log = xm->log;
        int error = clean ? xfs_log_mark_clean(xm) : 0;

        kmem_free(log->record, CHECKPOINT_CAPACITY);
        kmem_free(log, sizeof(*log));
        xm->log = NULL;
        return error;
}
