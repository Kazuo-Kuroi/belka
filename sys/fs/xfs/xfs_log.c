/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* Recognize a clean V2 journal. No replay or writeback. */
#include <sys/blkdev.h>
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

static int
scan_log(struct xfs_mount *xm, struct log_end *end, unsigned char *buf)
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
                        if (stamp >= XFS_LOG_MAGIC)
                                return EIO; /* cycle counter rollover */
                        if (pos + i == 0) {
                                cycle = stamp;
                                end->current = cycle;
                        }
                        if (cycle == 0 || stamp > cycle || stamp < cycle - 1)
                                return EIO;
                        if (stamp == cycle) {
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

int
xfs_clean_log(struct xfs_mount *xm)
{
        struct log_end end = { 0 };
        unsigned char *scratch = kmem_alloc(LOG_CHUNK, KM_SLEEP);
        struct xfs_log_record rec;
        uint64_t log_bytes, device_offset;
        unsigned char *record;
        size_t record_bytes, first;
        uint64_t frontier;
        int error = scan_log(xm, &end, scratch);

        if (error != 0)
                goto out;
        log_bytes = (uint64_t)xm->log_blocks * XFS_BLOCK_SIZE;
        error = EIO;
        if (log_bytes / XFS_LOG_BASIC > UINT32_MAX ||
            xfs_log_decode(end.header, xm->uuid, xm->sector_size,
                (uint32_t)(log_bytes / XFS_LOG_BASIC),
                (uint32_t)(end.at / XFS_LOG_BASIC), &rec) != 0 ||
            rec.operations != 1)
                goto out;

        record_bytes = (size_t)rec.disk_blocks * XFS_LOG_BASIC;
        frontier = end.last + XFS_LOG_BASIC;
        if (end.cycle != end.current)
                frontier += log_bytes;
        if (end.at + record_bytes != frontier)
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
        if (error == 0 &&
            (xfs_log_unpack(&rec, record, record + rec.header_bytes,
                (uint32_t)(log_bytes / XFS_LOG_BASIC)) != 0 ||
            !xfs_log_unmount(record + rec.header_bytes, rec.data_bytes,
                rec.format)))
                error = EIO;
        kmem_free(record, record_bytes);
out:
        kmem_free(scratch, LOG_CHUNK);
        return error;
}
