/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* Inspect the active V2 journal of an offline stock V4 image. */
#define _POSIX_C_SOURCE 200809L

#include <err.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fs/xfs/xfs_format.h"

#define XFS_TRANS_MAGIC 0x5452414eu
#define XFS_CHECKPOINT  40
#define XFS_LI_INODE    0x123bu
#define XFS_LI_BUF      0x123cu

/* Journal position in basic blocks, counted through the cycle boundary. */
struct journal {
        const unsigned char *log, *uuid;
        uint32_t blocks;
        unsigned alignment;
        unsigned char headers[XFS_LOG_MAXHDR], data[XFS_LOG_MAXDATA];
};

struct transaction {
        struct transaction *next;
        uint32_t tid, promised, regions, regions_left;
        uint32_t buffers, inodes;
        int header, split;
        size_t region_length;
        unsigned char prefix[16];
};

struct scan {
        struct transaction *active;
        uint64_t committed, buffers, inodes;
};

static uint64_t
position(const struct journal *j, uint64_t lsn)
{
        return (lsn >> 32) * j->blocks + (uint32_t)lsn;
}

static const unsigned char *
sector(const struct journal *j, uint64_t at)
{
        return j->log + (at % j->blocks) * XFS_LOG_BASIC;
}

static void
read_geometry(struct journal *j, const unsigned char *sb, uint64_t size)
{
        uint16_t version = xfs_be16(sb + 100);
        unsigned shift = sb[124], alignment = xfs_be16(sb + 102);
        uint32_t agblocks = xfs_be32(sb + 84), agcount = xfs_be32(sb + 88);
        uint64_t blocks = xfs_be64(sb + 8), start = xfs_be64(sb + 48);
        uint64_t logblocks = xfs_be32(sb + 96);
        uint64_t ag, agb, disk;

        if (xfs_be32(sb) != 0x58465342u || (version & 15) != 4 ||
            (version & 0x0400) == 0 || sb[126] != 0)
                errx(1, "expected a stock XFS V4 image with a V2 log");
        if (xfs_be32(sb + 4) != XFS_BLOCK_SIZE ||
            (alignment != 512 && alignment != 4096) ||
            (xfs_be32(sb + 196) > 1 && xfs_be32(sb + 196) != alignment) ||
            (xfs_be16(sb + 194) != 0 && xfs_be16(sb + 194) != alignment))
                errx(1, "unsupported block or log sector geometry");
        if (shift == 0 || shift > 31 || agblocks == 0 || agcount == 0 ||
            agblocks > (UINT64_C(1) << shift) || blocks == 0 ||
            blocks > size / XFS_BLOCK_SIZE ||
            (blocks - 1) / agblocks + 1 != agcount)
                errx(1, "invalid allocation group geometry");
        ag = start >> shift;
        agb = start & ((UINT64_C(1) << shift) - 1);
        if (ag >= agcount || agb == 0 || agb >= agblocks ||
            logblocks == 0 || logblocks > agblocks - agb ||
            logblocks > UINT32_MAX / (XFS_BLOCK_SIZE / XFS_LOG_BASIC))
                errx(1, "invalid internal log extent");
        disk = ag * agblocks + agb;
        if (disk >= blocks || logblocks > blocks - disk)
                errx(1, "internal log extends beyond the image");
        j->log = sb + disk * XFS_BLOCK_SIZE;
        j->uuid = sb + 32;
        j->blocks = (uint32_t)(logblocks * (XFS_BLOCK_SIZE / XFS_LOG_BASIC));
        j->alignment = alignment;
}

/* Require a contiguous current cycle and a complete final record. */
static uint64_t
log_head(const struct journal *j, struct xfs_log_record *last)
{
        uint64_t latest = 0, frontier = 0;
        uint32_t cycle = xfs_log_stamp(j->log);
        const unsigned char *header = NULL;

        if (cycle == 0 || cycle >= XFS_LOG_MAGIC)
                errx(1, "invalid journal cycle at block zero");
        for (uint32_t i = 0; i < j->blocks; i++) {
                const unsigned char *p = sector(j, i);
                uint32_t stamp = xfs_log_stamp(p);
                uint64_t pos = (uint64_t)stamp * j->blocks + i;

                if (stamp > cycle || (cycle > 1 && stamp < cycle - 1))
                        errx(1, "inconsistent journal cycle at block %u", i);
                if (stamp == cycle) {
                        if (i != 0 && pos != frontier)
                                errx(1, "gap in the current journal cycle");
                        frontier = pos + 1;
                }
                if (stamp != 0 && xfs_be32(p) == XFS_LOG_MAGIC &&
                    pos >= latest) {
                        latest = pos;
                        header = p;
                }
        }
        if (header == NULL || xfs_log_decode(header, j->uuid, j->alignment,
            j->blocks, (uint32_t)(latest % j->blocks), last) != 0 ||
            latest + last->disk_blocks != frontier)
                errx(1, "cannot identify a complete final journal record");
        return frontier;
}

static void
unpack(struct journal *j, uint64_t at, const struct xfs_log_record *rec)
{
        unsigned nheaders = rec->header_bytes / XFS_LOG_BASIC;

        for (unsigned i = 0; i < nheaders; i++)
                memcpy(j->headers + i * XFS_LOG_BASIC, sector(j, at + i),
                    XFS_LOG_BASIC);
        for (unsigned i = 0; i * XFS_LOG_BASIC < rec->data_bytes; i++) {
                size_t n = rec->data_bytes - i * XFS_LOG_BASIC;
                if (n > XFS_LOG_BASIC)
                        n = XFS_LOG_BASIC;
                memcpy(j->data + i * XFS_LOG_BASIC, sector(j, at + nheaders + i), n);
        }
        if (xfs_log_unpack(rec, j->headers, j->data, j->blocks) != 0)
                errx(1, "invalid cycle stamp or checksum at log block %u",
                    (uint32_t)rec->lsn);
}

static void
append_region(struct transaction *tx, const struct xfs_log_op *op)
{
        size_t copied = tx->region_length;

        if (op->length == 0 || op->length > SIZE_MAX - copied)
                errx(1, "invalid region length for transaction %" PRIx32, tx->tid);
        if (copied < sizeof(tx->prefix)) {
                size_t n = sizeof(tx->prefix) - copied;
                if (n > op->length)
                        n = op->length;
                memcpy(tx->prefix + copied, op->data, n);
        }
        tx->region_length += op->length;
}

static void
finish_region(struct transaction *tx)
{
        const unsigned char *p = tx->prefix;

        if (!tx->header) {
                if (tx->region_length != 16 || xfs_le32(p) != XFS_TRANS_MAGIC ||
                    xfs_le32(p + 4) != XFS_CHECKPOINT)
                        errx(1, "unsupported transaction header for %" PRIx32,
                            tx->tid);
                /* A Linux checkpoint stores the number of log vectors. */
                tx->promised = xfs_le32(p + 12);
                tx->header = 1;
        } else {
                if (tx->regions == tx->promised)
                        errx(1, "too many regions for transaction %" PRIx32,
                            tx->tid);
                tx->regions++;
                if (tx->regions_left != 0) {
                        tx->regions_left--;
                } else {
                        unsigned type = xfs_le16(p);
                        unsigned count = xfs_le16(p + 2);

                        if (tx->region_length < 4 || count == 0 ||
                            count - 1 > tx->promised - tx->regions)
                                errx(1, "bad item header for transaction %" PRIx32,
                                    tx->tid);
                        tx->regions_left = count - 1;
                        tx->buffers += type == XFS_LI_BUF;
                        tx->inodes += type == XFS_LI_INODE;
                }
        }
        tx->region_length = 0;
}

static void
transaction_op(struct scan *scan, const struct xfs_log_op *op)
{
        struct transaction **link = &scan->active, *tx;

        if (op->client != XFS_LOG_TRANS)
                errx(1, "unexpected log client %#x", op->client);
        while (*link != NULL && (*link)->tid != op->tid)
                link = &(*link)->next;
        tx = *link;

        if (op->flags == XFS_LOG_START) {
                if (tx != NULL || op->length != 0)
                        errx(1, "invalid start for transaction %" PRIx32, op->tid);
                tx = calloc(1, sizeof(*tx));
                if (tx == NULL)
                        err(1, "calloc");
                tx->tid = op->tid;
                *link = tx;
                return;
        }
        if (tx == NULL)
                errx(1, "log operation without a start for %" PRIx32, op->tid);
        if (op->flags == XFS_LOG_COMMIT) {
                if (!tx->header || tx->regions != tx->promised ||
                    tx->regions_left != 0 || tx->split || op->length != 0)
                        errx(1, "incomplete committed transaction %" PRIx32, tx->tid);
                scan->committed++;
                scan->buffers += tx->buffers;
                scan->inodes += tx->inodes;
                *link = tx->next;
                free(tx);
                return;
        }
        switch (op->flags) {
        case 0:
        case XFS_LOG_CONTINUE:
                if (tx->split)
                        errx(1, "missing continuation for %" PRIx32, tx->tid);
                break;
        case XFS_LOG_RESUME | XFS_LOG_CONTINUE:
        case XFS_LOG_RESUME | XFS_LOG_END:
                if (!tx->split)
                        errx(1, "unexpected continuation for %" PRIx32, tx->tid);
                break;
        default:
                errx(1, "unexpected operation flags %#x", op->flags);
        }
        append_region(tx, op);
        tx->split = (op->flags & XFS_LOG_CONTINUE) != 0;
        if (!tx->split)
                finish_region(tx);
}

static void
inspect(struct journal *j)
{
        struct xfs_log_record last;
        uint64_t head = log_head(j, &last);
        uint64_t at = position(j, last.tail);
        unsigned incomplete = 0;
        uint32_t previous = UINT32_MAX;
        struct scan scan = { 0 };

        unpack(j, position(j, last.lsn), &last);
        if (last.operations == 1 &&
            xfs_log_unmount(j->data, last.data_bytes, last.format)) {
                printf("clean: head=%" PRIu64 ":%" PRIu64 "\n",
                    head / j->blocks, head % j->blocks);
                return;
        }
        if (at > position(j, last.lsn) || head - at > j->blocks)
                errx(1, "invalid active journal window");
        printf("dirty: tail=%" PRIu64 ":%" PRIu64 " head=%" PRIu64 ":%" PRIu64 "\n",
            at / j->blocks, at % j->blocks, head / j->blocks, head % j->blocks);

        for (; at < head;) {
                uint32_t block = (uint32_t)(at % j->blocks);
                struct xfs_log_record rec;
                size_t cursor = 0;

                if (xfs_log_decode(sector(j, at), j->uuid, j->alignment,
                    j->blocks, block, &rec) != 0 || position(j, rec.lsn) != at ||
                    rec.disk_blocks > head - at ||
                    (previous != UINT32_MAX && rec.previous != previous))
                        errx(1, "invalid record in active journal at block %u", block);
                if (rec.format != XFS_LOG_LINUX_LE)
                        errx(1, "dirty log ABI %u is unsupported", rec.format);
                unpack(j, at, &rec);
                for (uint32_t i = 0; i < rec.operations; i++) {
                        struct xfs_log_op op;

                        if (xfs_log_next(j->data, rec.data_bytes, &cursor, &op) != 0)
                                errx(1, "invalid operation %u at log block %u", i, block);
                        transaction_op(&scan, &op);
                }
                previous = block;
                at += rec.disk_blocks;
        }
        while (scan.active != NULL) {
                struct transaction *next = scan.active->next;

                free(scan.active);
                scan.active = next;
                incomplete++;
        }
        printf("committed=%" PRIu64 " incomplete=%u buffers=%" PRIu64
            " inodes=%" PRIu64 "\n", scan.committed, incomplete,
            scan.buffers, scan.inodes);
}

int
main(int argc, char **argv)
{
        static struct journal j;
        struct stat st;
        const unsigned char *image;
        int fd;

        if (argc != 2)
                errx(1, "usage: xfs-logcheck image");
        fd = open(argv[1], O_RDONLY);
        if (fd < 0 || fstat(fd, &st) != 0)
                err(1, "%s", argv[1]);
        if (!S_ISREG(st.st_mode) || st.st_size < XFS_BLOCK_SIZE ||
            (uint64_t)st.st_size > SIZE_MAX)
                errx(1, "%s: expected an offline filesystem image", argv[1]);
        image = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (image == MAP_FAILED)
                err(1, "%s", argv[1]);
        close(fd);
        read_geometry(&j, image, (uint64_t)st.st_size);
        inspect(&j);
        return 0;
}
