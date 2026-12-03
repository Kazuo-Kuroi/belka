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

#define LOG_MAGIC       0xfeedbabe
#define LOG_CHUNK       (64 * 1024)
#define LOG_BASIC       512

struct log_end {
        uint32_t cycle;
        uint64_t at;
        uint64_t last;
        unsigned char header[LOG_BASIC];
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
                for (size_t i = 0; i < n; i += LOG_BASIC) {
                        const unsigned char *p = buf + i;
                        uint32_t stamp = xfs_be32(p);
                        int header = stamp == LOG_MAGIC;

                        if (header)
                                stamp = xfs_be32(p + 4);
                        if (stamp >= LOG_MAGIC)
                                return EIO; /* cycle counter rollover */
                        if (stamp < cycle)
                                continue;
                        if (stamp > cycle) {
                                /* A writer starts the next cycle at sector 0
                                 * or with a record crossing the end. In the
                                 * latter case a header of this cycle has yet
                                 * to reach disk and we refuse the mount. */
                                if (pos + i != 0)
                                        return EIO;
                                cycle = stamp;
                        }
                        if (stamp == 0)
                                continue;
                        if (pos + i != 0 && pos + i != end->last + LOG_BASIC)
                                return EIO;
                        end->last = pos + i;
                        if (header) {
                                end->cycle = stamp;
                                end->at = pos + i;
                                memcpy(end->header, p, LOG_BASIC);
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
        const unsigned char *h = end.header;
        uint64_t data, base, len, padded, headers, log_bytes;
        uint32_t format, size;
        int error = scan_log(xm, &end, scratch);

        if (error != 0)
                goto out;
        len = xfs_be32(h + 12);
        size = xfs_be32(h + 320);
        headers = ((uint64_t)size + 32767) / 32768 * LOG_BASIC;
        data = end.at + headers;
        padded = (headers + len + xm->sector_size - 1) &
            ~(uint64_t)(xm->sector_size - 1);
        format = xfs_be32(h + 300);
        log_bytes = (uint64_t)xm->log_blocks * XFS_BLOCK_SIZE;
        error = EIO;
        if (end.cycle == 0 || xfs_be32(h + 8) != 2 ||
            xfs_be32(h + 16) != end.cycle ||
            xfs_be32(h + 20) != end.at / LOG_BASIC ||
            xfs_be32(h + 40) != 1 || memcmp(h + 304, xm->uuid, 16) != 0 ||
            (format != 1 && format != 2 && format != 3) ||
            size < 16384 || size > 262144 || len < 20 || len > size ||
            end.at + padded > log_bytes ||
            end.at + padded - LOG_BASIC != end.last)
                goto out;
        base = xm->log_start * (XFS_BLOCK_SIZE / xm->dev->bd_secsize);
        error = blkdev_read(xm->dev, base + data / xm->dev->bd_secsize, scratch, 1);
        if (error == 0) {
                const unsigned char *p = scratch + data % xm->dev->bd_secsize;
                uint16_t magic = xfs_be16(p + 12);

                uint32_t payload = xfs_be32(p + 4);

                /* Linux leaves the length zero for its unmount item.
                 * mkfs.xfs records the eight bytes explicitly. */
                if (xfs_be32(p) != end.cycle || (payload != 0 && payload != 8) ||
                    p[8] != 0xaa || p[9] != 0x20 ||
                    magic != (format == 1 ? 0x6e55 : 0x556e))
                        error = EIO;
        }
out:
        kmem_free(scratch, LOG_CHUNK);
        return error;
}
