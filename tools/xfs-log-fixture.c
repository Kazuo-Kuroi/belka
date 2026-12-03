/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* Small synthetic rings for the host journal scanner. */
#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs/xfs/xfs_format.h"

#define RING_BLOCKS     32
#define IMAGE_BLOCKS    8

static unsigned char image[IMAGE_BLOCKS * XFS_BLOCK_SIZE];
static unsigned char *const ring = image + XFS_BLOCK_SIZE;
static const unsigned char uuid[16] = { 'x', 'f', 's', '-', 't', 'e', 's', 't' };

static void
put32(unsigned char *p, uint32_t v)
{
        for (unsigned i = 0; i < 4; i++)
                p[i] = (unsigned char)(v >> (24 - 8 * i));
}

static void
putle32(unsigned char *p, uint32_t v)
{
        for (unsigned i = 0; i < 4; i++)
                p[i] = (unsigned char)(v >> (8 * i));
}

static uint32_t
crc32c(uint32_t crc, const unsigned char *p, unsigned n)
{
        while (n-- != 0) {
                crc ^= *p++;
                for (unsigned bit = 0; bit < 8; bit++)
                        crc = (crc & 1) ? (crc >> 1) ^ 0x82f63b78u : crc >> 1;
        }
        return crc;
}

static void
record(unsigned at, unsigned cycle, unsigned tail, unsigned tail_cycle,
    const unsigned char *data, unsigned len, unsigned nops)
{
        unsigned char *h = ring + at * XFS_LOG_BASIC;
        unsigned char *p = ring + ((at + 1) % RING_BLOCKS) * XFS_LOG_BASIC;
        uint32_t crc;

        if (len > XFS_LOG_BASIC)
                abort();
        put32(h, XFS_LOG_MAGIC);
        put32(h + 4, cycle);
        put32(h + 8, 2);
        put32(h + 12, len);
        put32(h + 16, cycle);
        put32(h + 20, at);
        put32(h + 24, tail_cycle);
        put32(h + 28, tail);
        put32(h + 36, (at + RING_BLOCKS - 2) % RING_BLOCKS);
        put32(h + 40, nops);
        memcpy(h + 44, data, 4);
        put32(h + 300, XFS_LOG_LINUX_LE);
        memcpy(h + 304, uuid, sizeof(uuid));
        put32(h + 320, 32768);

        memcpy(p, data, len);
        put32(p, cycle + (at + 1 == RING_BLOCKS));
        crc = crc32c(UINT32_MAX, h, 328);
        putle32(h + 32, ~crc32c(crc, p, len));
}

static unsigned char *
op(unsigned char *p, unsigned tid, unsigned flags, const void *data,
    unsigned length)
{
        put32(p, tid);
        put32(p + 4, length);
        p[8] = XFS_LOG_TRANS;
        p[9] = (unsigned char)flags;
        if (length != 0)
                memcpy(p + 12, data, length);
        return p + 12 + length;
}

static void
transactions(unsigned at, unsigned cycle, int invalid)
{
        const unsigned char checkpoint[16] = {
                'N','A','R','T', 40,0,0,0, 0,0,0,0, 2,0,0,0
        };
        unsigned char buffer[24] = { 0x3c,0x12, 2,0, 0,0, 1,0,
                48,0,0,0,0,0,0,0, 1,0,0,0, 1,0,0,0 };
        const unsigned char update[64] = { 'r', 'e', 'd', 'o' };
        unsigned char data[XFS_LOG_BASIC] = { 0 };
        unsigned char *p;

        p = op(data, 1, XFS_LOG_START, NULL, 0);
        p = op(p, 1, 0, checkpoint, sizeof(checkpoint));
        p = op(p, 1, 0, buffer, sizeof(buffer));
        p = op(p, 1, XFS_LOG_CONTINUE, update, sizeof(update));
        record(at, cycle, at, cycle, data, (unsigned)(p - data), 4);

        memset(data, 0, sizeof(data));
        p = op(data, 2, XFS_LOG_START, NULL, 0);
        p = op(p, 2, 0, checkpoint, sizeof(checkpoint));
        p = op(p, 1, invalid ? 0 : XFS_LOG_RESUME | XFS_LOG_END,
            update, sizeof(update));
        p = op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        record((at + 2) % RING_BLOCKS, cycle + (at + 2 >= RING_BLOCKS),
            at, cycle, data, (unsigned)(p - data), 4);
}

static unsigned char *
checkpoint(unsigned char *p, unsigned tid, unsigned vectors)
{
        unsigned char header[16] = {
                'N','A','R','T', 40,0,0,0
        };

        putle32(header + 12, vectors);
        p = op(p, tid, XFS_LOG_START, NULL, 0);
        return op(p, tid, 0, header, sizeof(header));
}

static unsigned char *
buffer_format(unsigned char *p, unsigned tid, unsigned block,
    unsigned vectors, unsigned flags, unsigned bitmap)
{
        unsigned char header[24] = { 0x3c,0x12, 0,0, 0,0, 1,0,
                0,0,0,0,0,0,0,0, 1,0,0,0 };
        header[2] = (unsigned char)vectors;
        header[4] = (unsigned char)flags;
        putle32(header + 8, block);
        putle32(header + 20, bitmap);
        return op(p, tid, 0, header, sizeof(header));
}

static void
cancellation(void)
{
        unsigned char data[512], bytes[128];
        unsigned char *p;

        memset(data, 0, sizeof(data));
        memset(bytes, 'X', sizeof(bytes));
        p = checkpoint(data, 1, 3);
        p = buffer_format(p, 1, 48, 3, 0, 5);
        p = op(p, 1, 0, bytes, sizeof(bytes));
        p = op(p, 1, 0, bytes, sizeof(bytes));
        p = op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        record(0, 1, 0, 1, data, (unsigned)(p - data), 6);

        memset(data, 0, sizeof(data));
        p = checkpoint(data, 2, 3);
        p = buffer_format(p, 2, 48, 2, 0, 8);
        p = op(p, 2, 0, bytes, sizeof(bytes));
        p = buffer_format(p, 2, 48, 1, 2, 0);
        p = op(p, 2, XFS_LOG_COMMIT, NULL, 0);
        record(2, 1, 0, 1, data, (unsigned)(p - data), 6);

        memset(data, 0, sizeof(data));
        memset(bytes, 'R', sizeof(bytes));
        p = checkpoint(data, 3, 2);
        p = buffer_format(p, 3, 48, 2, 0, 2);
        p = op(p, 3, 0, bytes, sizeof(bytes));
        p = op(p, 3, XFS_LOG_COMMIT, NULL, 0);
        record(4, 1, 0, 1, data, (unsigned)(p - data), 5);

        /* This checkpoint never committed. Its cancellation has no effect. */
        memset(data, 0, sizeof(data));
        p = checkpoint(data, 4, 1);
        p = buffer_format(p, 4, 48, 1, 2, 0);
        record(6, 1, 0, 1, data, (unsigned)(p - data), 3);
}

static void
scatter(void)
{
        unsigned char data[512] = { 0 }, bytes[128];
        unsigned char *p = checkpoint(data, 1, 3);

        p = buffer_format(p, 1, 48, 3, 0, 5);
        memset(bytes, 'A', sizeof(bytes));
        p = op(p, 1, 0, bytes, sizeof(bytes));
        memset(bytes, 'B', sizeof(bytes));
        p = op(p, 1, 0, bytes, sizeof(bytes));
        p = op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        record(0, 1, 0, 1, data, (unsigned)(p - data), 6);
}

static void
invalid_buffer(const char *kind)
{
        unsigned char data[512] = { 0 }, bytes[256] = { 1 };
        unsigned char *p = checkpoint(data, 1, 2);
        unsigned char *format = p + 12;
        unsigned block = strcmp(kind, "target") == 0 ? 8 : 48;

        p = buffer_format(p, 1, block, 2, 0, 5);
        if (strcmp(kind, "unsupported") == 0)
                format[0] = 0x3b;
        p = op(p, 1, 0, bytes, sizeof(bytes));
        p = op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        record(0, 1, 0, 1, data, (unsigned)(p - data), 5);
}

int
main(int argc, char **argv)
{
        FILE *out;

        if (argc != 3)
                errx(1, "usage: xfs-log-fixture output fixture");
        memcpy(image, "XFSB", 4);
        put32(image + 4, XFS_BLOCK_SIZE);
        put32(image + 12, IMAGE_BLOCKS);
        memcpy(image + 32, uuid, sizeof(uuid));
        put32(image + 52, 1);
        put32(image + 84, IMAGE_BLOCKS);
        put32(image + 88, 1);
        put32(image + 96, RING_BLOCKS * XFS_LOG_BASIC / XFS_BLOCK_SIZE);
        image[100] = 4;
        image[101] = 4;
        image[102] = 2;
        image[124] = 3;

        if (strcmp(argv[2], "clean") == 0) {
                unsigned char payload[20] = { [8] = XFS_LOG_CLIENT,
                        [9] = XFS_LOG_UNMOUNT, [12] = 0x6e, [13] = 0x55 };
                record(0, 1, 0, 1, payload, sizeof(payload), 1);
        } else if (strcmp(argv[2], "wrap") == 0) {
                for (unsigned i = 0; i < RING_BLOCKS; i++)
                        put32(ring + i * XFS_LOG_BASIC, 1);
                transactions(RING_BLOCKS - 1, 1, 0);
        } else if (strcmp(argv[2], "dirty") == 0) {
                transactions(0, 1, 0);
        } else if (strcmp(argv[2], "crc") == 0) {
                transactions(0, 1, 0);
                ring[3 * XFS_LOG_BASIC + 24] ^= 1;
        } else if (strcmp(argv[2], "sequence") == 0) {
                transactions(0, 1, 1);
        } else if (strcmp(argv[2], "cancel") == 0) {
                cancellation();
        } else if (strcmp(argv[2], "scatter") == 0) {
                scatter();
        } else if (strcmp(argv[2], "bitmap") == 0 ||
            strcmp(argv[2], "target") == 0 ||
            strcmp(argv[2], "unsupported") == 0) {
                invalid_buffer(argv[2]);
        } else {
                errx(1, "unknown fixture %s", argv[2]);
        }
        out = fopen(argv[1], "wb");
        if (out == NULL || fwrite(image, sizeof(image), 1, out) != 1 ||
            fclose(out) != 0)
                err(1, "%s", argv[1]);
        return 0;
}
