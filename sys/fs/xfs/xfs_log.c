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

struct xfs_recovery {
        struct blkdev *dev;
        uint64_t blocks, log_first, log_sectors, marker_first;
        unsigned log_sector_step;
        size_t marker_sectors;
        int attempted;
        unsigned char marker[XFS_LOG_MAXHDR + XFS_BLOCK_SIZE];
};

static int
scan_log(struct xfs_mount *xm, struct log_end *end, unsigned char *buf,
    int find_header, const struct xfs_recovery *skip_body)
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
                                uint64_t start = skip_body->marker_first * xm->dev->bd_secsize;
                                uint64_t at = pos + i;
                                uint64_t distance = (at + bytes - start) % bytes;

                                if (distance >= xm->dev->bd_secsize &&
                                    distance < skip_body->marker_sectors * xm->dev->bd_secsize) {
                                        /* Recover the previous cycle at these free slots. */
                                        stamp = xfs_be32(skip_body->marker + 4) - (at >= start);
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
read_log_end(struct xfs_mount *xm, struct xfs_log_record *rec, uint32_t *size,
    int *clean, int find_header, const struct xfs_recovery *skip_body)
{
        struct log_end end = { 0 };
        unsigned char *scratch;
        uint64_t log_bytes, device_offset;
        unsigned char *record;
        size_t record_bytes, first;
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
        first = log_bytes - end.at < record_bytes ?
            (size_t)(log_bytes - end.at) : record_bytes;
        record = kmem_alloc(record_bytes, KM_SLEEP);
        device_offset = (xm->log_start * XFS_BLOCK_SIZE + end.at) /
            xm->dev->bd_secsize;
        error = blkdev_read(xm->dev, device_offset, record,
            first / xm->dev->bd_secsize);
        if (error == 0 && first < record_bytes)
                error = blkdev_read(xm->dev, xm->log_start * XFS_BLOCK_SIZE /
                    xm->dev->bd_secsize, record + first,
                    (record_bytes - first) / xm->dev->bd_secsize);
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

        r->blocks = xm->blocks * (XFS_BLOCK_SIZE / r->dev->bd_secsize);
        r->log_first = xm->log_start * (XFS_BLOCK_SIZE / r->dev->bd_secsize);
        r->log_sectors = ring / step;
        r->marker_first = offset / step;
        r->marker_sectors = (unsigned)count / step;
        r->log_sector_step = xm->sector_size / r->dev->bd_secsize;
        return 0;
}

static int
check_unpublished_body(const struct xfs_recovery *r)
{
        unsigned ss = r->dev->bd_secsize;
        unsigned char *sector;
        int error = EIO;

        if (r->marker_sectors < 2)
                return EIO;
        sector = kmem_alloc(ss, KM_SLEEP);
        for (size_t i = 0; i < r->marker_sectors; i++) {
                uint64_t at = (r->marker_first + i) % r->log_sectors;

                error = blkdev_read(r->dev, r->log_first + at, sector, 1);
                if (error != 0)
                        break;
                if (i == 0 ? xfs_log_stamp(sector) != xfs_be32(r->marker + 4) - 1 :
                    memcmp(sector, r->marker + i * ss, ss) != 0) {
                        error = EIO;
                        break;
                }
        }
        kmem_free(sector, ss);
        return error;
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
            prepare_clean_record(xm, r, &last, size) != 0 ||
            check_unpublished_body(r) != 0 ||
            read_log_end(xm, &intact, &size, &clean, 0, r) != 0 ||
            intact.lsn != last.lsn || clean)
                return EIO;
        return 0;
}

int
xfs_recovery_begin(struct xfs_mount *xm, struct xfs_recovery **out)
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
        if (error == 0)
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

static int
write_marker(struct xfs_recovery *r)
{
        struct blkdev *dev = r->dev;
        unsigned ss = dev->bd_secsize;
        size_t left = r->marker_sectors - 1;
        int error;

        /* Keep the header out of the device until the body is durable. */
        if (left != 0) {
                uint64_t offset = (r->marker_first + 1) % r->log_sectors;
                size_t first = r->log_sectors - offset < left ?
                    (size_t)(r->log_sectors - offset) : left;

                error = blkdev_write(dev, r->log_first + offset, r->marker + ss, first);
                if (error == 0 && first < left)
                        error = blkdev_write(dev, r->log_first,
                            r->marker + (1 + first) * ss, left - first);
                if (error != 0 || (error = blkdev_flush(dev)) != 0)
                        return error;
        }
        error = blkdev_write(dev, r->log_first + r->marker_first, r->marker, 1);
        return error == 0 ? blkdev_flush(dev) : error;
}

int
xfs_recovery_write(struct xfs_recovery *r, const struct xfs_recovery_write *map,
    size_t count)
{
        uint64_t previous = 0, log_end = r->log_first + r->log_sectors;
        int error;

        if (r->attempted)
                return EALREADY;
        if (count != 0 && map == NULL)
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
        return write_marker(r);
}
