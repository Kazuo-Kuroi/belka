/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* Ordinary XFS V4 metadata buffers in a private, disposable image. */
#define _POSIX_C_SOURCE 200809L

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "fs/xfs/xfs_format.h"
#include "xfs-log-replay.h"

#define XFS_BLF_CANCEL          0x0002u
#define XFS_BLFT_SHIFT          11
#define XFS_BLFT_BTREE          4
#define XFS_BLFT_DINO           8
#define XFS_BLFT_SB             18
#define XFS_BUF_CHUNK           128
#define XFS_BUF_MAX_BYTES       (64 * 1024)
#define XFS_BUF_MAP_WORDS       (XFS_BUF_MAX_BYTES / XFS_BUF_CHUNK / 32)
#define CANCEL_BUCKETS          64

struct replay_buffer {
        struct replay_buffer *next, *cancel_next;
        uint64_t block;
        unsigned sectors;
        int cancelled;
        int skip;
        uint32_t map[XFS_BUF_MAP_WORDS];
        unsigned char data[];
};

struct xfs_replay_tx {
        struct xfs_replay_tx *next;
        struct replay_buffer *buffers;
};

static int
dirty_bit(const struct replay_buffer *buf, unsigned bit)
{
        return (buf->map[bit / 32] >> (bit % 32)) & 1;
}

static unsigned
buffer_chunks(unsigned sectors)
{
        return sectors * (XFS_LOG_BASIC / XFS_BUF_CHUNK);
}

static struct replay_buffer *
decode_buffer(const struct xfs_replay *rp, uint32_t tid,
    const struct xfs_log_region **region)
{
        const unsigned char *p = (*region)->bytes;
        size_t length = (*region)->length;
        struct replay_buffer *buf;
        unsigned regions, flags, type, sectors, chunks, words, dirty = 0;
        unsigned bit = 0, copied = 0;
        uint64_t block;
        int cancelled;

        if (length < 4 || xfs_le16(p) != XFS_LI_BUF)
                errx(1, "unsupported replay item %#x in checkpoint %" PRIx32,
                    length >= 2 ? xfs_le16(p) : 0, tid);
        if (length < 20)
                errx(1, "short buffer format in checkpoint %" PRIx32, tid);
        regions = xfs_le16(p + 2);
        flags = xfs_le16(p + 4);
        cancelled = (flags & XFS_BLF_CANCEL) != 0;
        type = flags >> XFS_BLFT_SHIFT;
        sectors = xfs_le16(p + 6);
        block = (uint64_t)xfs_le32(p + 12) << 32 | xfs_le32(p + 8);
        words = xfs_le32(p + 16);
        chunks = buffer_chunks(sectors);
        if ((flags & ((1u << XFS_BLFT_SHIFT) - 1) & ~XFS_BLF_CANCEL) != 0 ||
            type == XFS_BLFT_DINO || type > XFS_BLFT_SB ||
            (type != 0 && type < XFS_BLFT_BTREE))
                errx(1, "unsupported buffer flags %#x in checkpoint %" PRIx32,
                    flags, tid);
        if (sectors == 0 || sectors > XFS_BUF_MAX_BYTES / XFS_LOG_BASIC ||
            block >= rp->fs_sectors || sectors > rp->fs_sectors - block ||
            block % rp->sector_step != 0 || sectors % rp->sector_step != 0 ||
            (block < rp->log_sector + rp->log_sectors &&
                block + sectors > rp->log_sector))
                errx(1, "invalid buffer destination in checkpoint %" PRIx32, tid);
        if (words != (chunks + 31) / 32 || length != 20 + (size_t)words * 4)
                errx(1, "invalid buffer map size in checkpoint %" PRIx32, tid);
        for (unsigned i = 0; i < words * 32; i++) {
                unsigned marked = (xfs_le32(p + 20 + (i / 32) * 4) >> (i % 32)) & 1;

                if (marked && i >= chunks)
                        errx(1, "dirty bitmap exceeds buffer in checkpoint %" PRIx32,
                            tid);
                dirty += marked;
        }
        if ((cancelled && (regions != 1 || dirty != 0)) ||
            (!cancelled && (regions < 2 || dirty == 0)))
                errx(1, "invalid buffer item in checkpoint %" PRIx32, tid);

        buf = calloc(1, sizeof(*buf) + (size_t)dirty * XFS_BUF_CHUNK);
        if (buf == NULL)
                err(1, "allocate replay buffer");
        buf->block = block;
        buf->sectors = sectors;
        buf->cancelled = cancelled;
        for (unsigned i = 0; i < words; i++)
                buf->map[i] = xfs_le32(p + 20 + i * 4);

        *region = (*region)->next;
        for (unsigned i = 1; i < regions; i++) {
                const struct xfs_log_region *run = *region;
                unsigned count;

                if (run == NULL || run->length == 0 ||
                    run->length % XFS_BUF_CHUNK != 0 ||
                    run->length / XFS_BUF_CHUNK > dirty - copied)
                        errx(1, "invalid buffer data region in checkpoint %" PRIx32,
                            tid);
                count = (unsigned)(run->length / XFS_BUF_CHUNK);
                while (bit < chunks && !dirty_bit(buf, bit))
                        bit++;
                if (count > chunks - bit)
                        errx(1, "buffer data exceeds bitmap in checkpoint %" PRIx32,
                            tid);
                for (unsigned j = 0; j < count; j++)
                        if (!dirty_bit(buf, bit + j))
                                errx(1, "buffer data spans a bitmap gap in checkpoint %"
                                    PRIx32, tid);
                memcpy(buf->data + (size_t)copied * XFS_BUF_CHUNK, run->bytes,
                    run->length);
                bit += count;
                copied += count;
                *region = run->next;
        }
        if (copied != dirty)
                errx(1, "missing dirty buffer data in checkpoint %" PRIx32, tid);
        return buf;
}

void
xfs_replay_commit(struct xfs_replay *rp, uint32_t tid,
    const struct xfs_log_region *region)
{
        struct xfs_replay_tx *tx = calloc(1, sizeof(*tx));
        struct replay_buffer **link;

        if (tx == NULL)
                err(1, "allocate replay checkpoint");
        link = &tx->buffers;
        while (region != NULL) {
                *link = decode_buffer(rp, tid, &region);
                link = &(*link)->next;
        }
        tx->next = rp->committed;
        rp->committed = tx;
}

static unsigned
bucket(const struct replay_buffer *buf)
{
        return (unsigned)((buf->block ^ (buf->block >> 32) ^ buf->sectors) %
            CANCEL_BUCKETS);
}

/*
 * In reverse commit order, any cancellation already seen suppresses
 * earlier writes to the exact buffer. Cancellations within the same
 * checkpoint also suppress its writes. Publication uses commit order.
 */
void
xfs_replay_apply(struct xfs_replay *rp, unsigned char *image)
{
        struct replay_buffer *cancel[CANCEL_BUCKETS] = { 0 };
        struct xfs_replay_tx *forward = NULL;
        uint64_t applied = 0, suppressed = 0;

        while (rp->committed != NULL) {
                struct xfs_replay_tx *tx = rp->committed;

                rp->committed = tx->next;
                for (struct replay_buffer *b = tx->buffers; b != NULL; b = b->next) {
                        if (b->cancelled) {
                                unsigned slot = bucket(b);

                                b->cancel_next = cancel[slot];
                                cancel[slot] = b;
                        }
                }
                for (struct replay_buffer *b = tx->buffers; b != NULL; b = b->next) {
                        if (b->cancelled)
                                continue;
                        for (const struct replay_buffer *c = cancel[bucket(b)];
                            c != NULL; c = c->cancel_next) {
                                if (b->block == c->block && b->sectors == c->sectors) {
                                        b->skip = 1;
                                        break;
                                }
                        }
                }
                tx->next = forward;
                forward = tx;
        }

        while (forward != NULL) {
                struct xfs_replay_tx *tx = forward;

                forward = tx->next;
                while (tx->buffers != NULL) {
                        struct replay_buffer *b = tx->buffers;

                        tx->buffers = b->next;
                        if (b->skip) {
                                suppressed++;
                        } else if (!b->cancelled) {
                                unsigned char *dst = image + b->block * XFS_LOG_BASIC;
                                const unsigned char *src = b->data;

                                for (unsigned i = 0; i < buffer_chunks(b->sectors); i++) {
                                        if (dirty_bit(b, i)) {
                                                memcpy(dst + i * XFS_BUF_CHUNK, src,
                                                    XFS_BUF_CHUNK);
                                                src += XFS_BUF_CHUNK;
                                        }
                                }
                                applied++;
                        }
                        free(b);
                }
                free(tx);
        }
        printf("replay: applied=%" PRIu64 " suppressed=%" PRIu64 "\n",
            applied, suppressed);
}

static int
save_image(int fd, const unsigned char *image, size_t size)
{
        static const unsigned char zero[64 * 1024];
        size_t pos = 0;

        while (pos < size) {
                size_t n = size - pos < sizeof(zero) ? size - pos : sizeof(zero);

                if (memcmp(image + pos, zero, n) != 0) {
                        size_t done = 0;

                        while (done < n) {
                                ssize_t written = pwrite(fd, image + pos + done,
                                    n - done, (off_t)(pos + done));
                                if (written < 0 && errno == EINTR)
                                        continue;
                                if (written <= 0) {
                                        if (written == 0)
                                                errno = EIO;
                                        return -1;
                                }
                                done += (size_t)written;
                        }
                }
                pos += n;
        }
        if (ftruncate(fd, (off_t)size) != 0)
                return -1;
        return fsync(fd);
}

void
xfs_replay_save(const char *path, const unsigned char *image, size_t size)
{
        static const char suffix[] = ".xfs-test.XXXXXX";
        size_t length = strlen(path);
        char *temp;
        int fd, error;

        if (length > SIZE_MAX - sizeof(suffix))
                errx(1, "output pathname too long");
        temp = malloc(length + sizeof(suffix));
        if (temp == NULL)
                err(1, "allocate output pathname");
        memcpy(temp, path, length);
        memcpy(temp + length, suffix, sizeof(suffix));
        fd = mkstemp(temp);
        if (fd < 0)
                err(1, "%s", temp);

        error = save_image(fd, image, size) == 0 ? 0 : errno;
        if (close(fd) != 0 && error == 0)
                error = errno;
        if (error == 0 && link(temp, path) != 0)
                error = errno;
        if (unlink(temp) != 0 && error == 0)
                error = errno;
        free(temp);
        if (error != 0) {
                errno = error;
                err(1, "%s", path);
        }
}
