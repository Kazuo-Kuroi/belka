/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* Synthetic images for the host journal scanner. */
#define _POSIX_C_SOURCE 200809L

#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "fs/xfs/xfs_format.h"

#define RING_BLOCKS     32
#define IMAGE_BLOCKS    8
#define LARGE_IMAGE_BLOCKS 24
#define TREE_IMAGE_BLOCKS  2112

static unsigned char small_image[TREE_IMAGE_BLOCKS * XFS_BLOCK_SIZE];
static unsigned char *image = small_image;
static unsigned char *ring = small_image + XFS_BLOCK_SIZE;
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
        header[5] = (unsigned char)(flags >> 8);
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
                format[0] = 0x3d;
        p = op(p, 1, 0, bytes, sizeof(bytes));
        p = op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        record(0, 1, 0, 1, data, (unsigned)(p - data), 5);
}

static void
extent_intents(const char *kind)
{
        unsigned char data[512] = { 0 }, efi[48] = { 0 }, efd[40] = { 0 };
        unsigned char bytes[128] = { 'E', 'F', 'D' };
        int done_only = strcmp(kind, "efi-done-only") == 0;
        int pending = strcmp(kind, "efi-pending") == 0;
        int duplicate = strcmp(kind, "efi-duplicate") == 0;
        int reuse = strcmp(kind, "efi-reuse") == 0;
        unsigned char *p = checkpoint(data, 1, 1);
        unsigned nops;

        putle32(efi, XFS_LI_EFI | (1u << 16));
        putle32(efi + 4, strcmp(kind, "efi-size") == 0 ? 4 : 2);
        putle32(efi + 8, 0xdeadbeef);
        putle32(efi + 12, 0x12345678);
        putle32(efi + 16, strcmp(kind, "efi-range") == 0 ? 4 : 5);
        putle32(efi + 24, 1);
        putle32(efi + 32, 6);
        putle32(efi + 40, 2);
        putle32(efd, XFS_LI_EFD | (1u << 16));
        memcpy(efd + 4, efi + 4, 12);
        memcpy(efd + 16, efi + 16, 12);
        memcpy(efd + 28, efi + 32, 12);

        if (done_only)
                p = op(p, 1, 0, efd, sizeof(efd));
        else
                p = op(p, 1, 0, efi, sizeof(efi));
        p = op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        record(0, 1, 0, 1, data, (unsigned)(p - data), 4);
        if (done_only)
                return;

        memset(data, 0, sizeof(data));
        p = checkpoint(data, 2, 3 + reuse);
        if (duplicate)
                p = op(p, 2, 0, efi, sizeof(efi));
        else
                p = op(p, 2, 0, efd, sizeof(efd));
        if (reuse)
                p = op(p, 2, 0, efi, sizeof(efi));
        p = buffer_format(p, 2, 56, 2, 0, 1);
        p = op(p, 2, 0, bytes, sizeof(bytes));
        nops = 5 + reuse;
        if (!pending) {
                p = op(p, 2, XFS_LOG_COMMIT, NULL, 0);
                nops++;
        }
        record(2, 1, 0, 1, data, (unsigned)(p - data), nops);
}

static void
inode_links(const char *kind)
{
        unsigned char data[512] = { 0 }, first[128], last[256];
        unsigned char *home = image + 48 * XFS_LOG_BASIC;
        unsigned char *p = checkpoint(data, 1, 3);
        int bad_home = strcmp(kind, "inode-links-home") == 0;
        int zero = strcmp(kind, "inode-links-zero") == 0;
        int cancel = strcmp(kind, "inode-links-cancel") == 0;

        image[104] = 1;
        image[123] = 4;
        memset(home, 0xcc, XFS_LOG_BASIC);
        memcpy(home, "IN", 2);
        home[4] = 2;
        if (!bad_home) {
                memcpy(home + 256, "IN", 2);
                home[260] = 2;
        }
        memset(first, 'a', sizeof(first));
        memset(last, 'b', sizeof(last));
        put32(first + 96, UINT32_MAX);
        put32(last + 96, zero ? 0 : 96);
        p = buffer_format(p, 1, 48, 3, 0x4001, 13);
        p = op(p, 1, 0, first, sizeof(first));
        p = op(p, 1, 0, last, sizeof(last));
        p = op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        record(0, 1, 0, 1, data, (unsigned)(p - data), 6);
        if (cancel) {
                p = checkpoint(data, 2, 1);
                p = buffer_format(p, 2, 48, 1, 0x4002, 0);
                p = op(p, 2, XFS_LOG_COMMIT, NULL, 0);
                record(2, 1, 0, 1, data, (unsigned)(p - data), 4);
        }
}

static void
inode_checkpoint(const char *kind)
{
        unsigned char data[512] = { 0 }, core[96] = { 0 }, format[56] = { 0 };
        unsigned char local[8] = { 0,0,0,0,0,97,0,0 };
        unsigned char extent[16] = { [13] = 0xe0, [15] = 1 };
        unsigned char attrs[8] = { 0,8,1,0, 1,0,0,'x' };
        unsigned char data_root[88] = { 0 }, attr_root[40] = { 0 };
        unsigned char *home = image + 97 * 256;
        unsigned char *p;
        int alloc = strcmp(kind, "inode-allocated") == 0;
        int mixed = alloc || strcmp(kind, "inode-mixed") == 0;
        int cancel = strcmp(kind, "inode-cancel") == 0;
        int stale = strcmp(kind, "inode-stale") == 0;
        int wrap = strcmp(kind, "inode-wrap") == 0;
        int extents = strcmp(kind, "inode-extents") == 0;
        int btree = strncmp(kind, "inode-btree", sizeof("inode-btree") - 1) == 0;
        unsigned home_flush = stale ? 3 : (wrap ? 65535 : 1);
        unsigned nops = 6;

        image[104] = 1;
        image[123] = 4;
        memset(home, 0xcc, 256);
        home[0] = 'I';
        home[1] = 'N';
        home[4] = 2;
        home[30] = (unsigned char)(home_flush >> 8);
        home[31] = (unsigned char)home_flush;

        format[0] = 0x3b;
        format[1] = 0x12;
        putle32(format + 2, 3 | (3u << 16)); /* vectors and flags */
        format[10] = 6;
        putle32(format + 16, strcmp(kind, "inode-target") == 0 ? 98 : 97);
        putle32(format + 40, 48);
        putle32(format + 48, 1);
        putle32(format + 52, 256);
        core[0] = 'N';
        core[1] = 'I';
        core[2] = 0xed;
        core[3] = 0x41; /* Directory, mode 0755. */
        core[4] = 2;
        core[5] = 1;
        putle32(core + 8, 0x12345678);
        putle32(core + 16, 2);
        core[30] = 2;
        putle32(core + 32, 0x12345678);
        putle32(core + 36, 123456789);
        putle32(core + 56, 6);
        if (extents || btree) {
                format[2] = 4;
                format[4] = 0x45; /* core, data extents, local attributes */
                format[8] = sizeof(attrs);
                format[10] = sizeof(extent);
                core[2] = 0xa4;
                core[3] = 0x81; /* regular file, mode 0644 */
                core[5] = 2;
                putle32(core + 56, 4096);
                putle32(core + 64, 1);
                putle32(core + 76, 1);
                core[82] = 8;   /* split at byte 64 of the literal area */
                core[83] = 1;
        }
        if (btree) {
                format[4] = 0x09; /* core and data B+tree root */
                format[5] = 0x01; /* attribute B+tree root */
                format[8] = sizeof(attr_root);
                format[10] = sizeof(data_root);
                core[5] = core[83] = 3;
                putle32(core + 56, 49152);
                putle32(core + 64, 7);
                putle32(core + 76, 4);
                core[80] = 1;

                memcpy(data_root, "BMAP", 4);
                put32(data_root + 4, (1u << 16) | 2);
                memset(data_root + 8, 0xff, 16);
                if (strcmp(kind, "inode-btree-order") != 0)
                        put32(data_root + 36, 9);
                put32(data_root + 60, 5);
                put32(data_root + 68, 7);

                memcpy(attr_root, "BMAP", 4);
                put32(attr_root + 4, (1u << 16) | 1);
                memset(attr_root + 8, 0xff, 16);
                put32(attr_root + 36, strcmp(kind, "inode-btree-target") == 0 ? 4 : 7);
        }

        p = checkpoint(data, 1, 3 + (mixed ? 2 : cancel) + (extents || btree));
        p = op(p, 1, 0, format, sizeof(format));
        p = op(p, 1, 0, core, sizeof(core));
        if (btree) {
                p = op(p, 1, 0, data_root, sizeof(data_root));
                p = op(p, 1, 0, attr_root, sizeof(attr_root));
                nops++;
        } else if (extents) {
                p = op(p, 1, 0, extent, sizeof(extent));
                p = op(p, 1, 0, attrs, sizeof(attrs));
                nops++;
        } else {
                p = op(p, 1, 0, local, sizeof(local));
        }
        if (mixed) {
                unsigned char before[128];

                memcpy(before, home, sizeof(before));
                before[96] = 0xde;
                before[97] = 0xad;
                before[98] = 0xbe;
                before[99] = 0xef;
                if (alloc) {
                        home[0] = 0;   /* only the logged buffer initializes it */
                        put32(before + 96, UINT32_MAX);
                }
                p = buffer_format(p, 1, 48, 2, alloc ? 0x4000 : 0, 4);
                p = op(p, 1, 0, before, sizeof(before));
                nops += 2;
        }
        if (cancel) {
                p = buffer_format(p, 1, 48, 1, 2, 0);
                nops++;
        }
        p = op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        record(0, 1, 0, 1, data, (unsigned)(p - data), nops);
}

static void
extent_free_image(const char *kind)
{
        unsigned char data[512] = { 0 }, efi[48] = { 0 };
        unsigned char *agf = image + XFS_LOG_BASIC;
        unsigned char *agi = agf + XFS_LOG_BASIC;
        unsigned char *agfl = agi + XFS_LOG_BASIC;
        unsigned char *bno = image + 5 * XFS_BLOCK_SIZE;
        unsigned char *cnt = image + 6 * XFS_BLOCK_SIZE;
        unsigned char *p = checkpoint(data, 1, 1);
        unsigned second = 20;

        put32(image + 12, LARGE_IMAGE_BLOCKS);
        put32(image + 84, LARGE_IMAGE_BLOCKS);
        put32(image + 148, 6);
        image[124] = 5;
        if (strcmp(kind, "free-lazy") == 0) {
                image[100] |= 0x80;
                put32(image + 200, 2);
        }

        memcpy(agf, "XAGF", 4);
        put32(agf + 4, 1);
        put32(agf + 12, LARGE_IMAGE_BLOCKS);
        put32(agf + 16, 5);
        put32(agf + 20, 6);
        put32(agf + 28, 1);
        put32(agf + 32, 1);
        put32(agf + 40, 127);
        put32(agf + 48, 2);
        put32(agf + 52, 4);
        put32(agf + 56, 2);
        put32(agi, XFS_AGI_MAGIC);
        put32(agi + 4, 1);
        put32(agi + 12, LARGE_IMAGE_BLOCKS);
        put32(agi + 20, 7);
        put32(agfl + 127 * 4, 8);
        put32(agfl, 23);

        memcpy(bno, "ABTB", 4);
        put32(bno + 4, 2);
        memset(bno + 8, 0xff, 8);
        put32(bno + 16, 9);
        put32(bno + 20, 2);
        put32(bno + 24, 14);
        put32(bno + 28, 2);
        memcpy(cnt, bno, 32);
        memcpy(cnt, "ABTC", 4);
        if (strcmp(kind, "free-bad-tree") == 0)
                put32(cnt + 24, 15);
        if (strcmp(kind, "free-overlap") == 0)
                second = 12;
        if (strcmp(kind, "free-reserved") == 0)
                second = 23;

        putle32(efi, XFS_LI_EFI | (1u << 16));
        putle32(efi + 4, 2);
        putle32(efi + 8, 7);
        putle32(efi + 16, 11);
        putle32(efi + 24, 3);
        putle32(efi + 32, second);
        putle32(efi + 40, 1);
        p = op(p, 1, 0, efi, sizeof(efi));
        p = op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        record(0, 1, 0, 1, data, (unsigned)(p - data), 4);
}

static void
free_space_tree(unsigned root_agb, unsigned first_agb, const char *magic,
    unsigned leaves, unsigned count)
{
        unsigned char *root = image + root_agb * XFS_BLOCK_SIZE;
        unsigned ptr_offset = 16 + ((XFS_BLOCK_SIZE - 16) / 12) * 8;

        memcpy(root, magic, 4);
        put32(root + 4, leaves == 1 ? count : (1u << 16) | leaves);
        memset(root + 8, 0xff, 8);
        for (unsigned i = 0; i < leaves; i++) {
                unsigned agb = leaves == 1 ? root_agb : first_agb + i;
                unsigned char *leaf = image + agb * XFS_BLOCK_SIZE;
                unsigned start = 32 + i * count * 2;

                if (leaves != 1) {
                        put32(root + 16 + i * 8, start);
                        put32(root + 20 + i * 8, 1);
                        put32(root + ptr_offset + i * 4, agb);
                }
                memcpy(leaf, magic, 4);
                put32(leaf + 4, count);
                put32(leaf + 8, i == 0 ? UINT32_MAX : agb - 1);
                put32(leaf + 12, i + 1 == leaves ? UINT32_MAX : agb + 1);
                for (unsigned j = 0; j < count; j++) {
                        put32(leaf + 16 + j * 8, start + j * 2);
                        put32(leaf + 20 + j * 8, 1);
                }
        }
}

static void
free_multilevel_image(const char *kind)
{
        unsigned char data[512] = { 0 }, efi[64] = { 0 };
        unsigned char *agf = image + XFS_LOG_BASIC;
        unsigned char *agi = agf + XFS_LOG_BASIC;
        unsigned char *agfl = agi + XFS_LOG_BASIC;
        unsigned char *p = checkpoint(data, 1, 1);
        int refill = strcmp(kind, "free-root-refill") == 0;
        int round_trip = strcmp(kind, "free-root-round-trip") == 0;
        unsigned leaves = strcmp(kind, "free-root-split") == 0 || round_trip ||
            refill ? 1 : 2;
        unsigned count = leaves == 1 || strcmp(kind, "free-tree-singleton") == 0 ||
            strcmp(kind, "free-tree-grow") == 0 ? 510 : 255;
        unsigned start = refill ? 1200 : 30;
        unsigned blocks = refill ? 64 : 1;
        unsigned flcount = 0, tree_blocks, free_blocks;

        if ((leaves == 1 && !refill) || strcmp(kind, "free-tree-grow") == 0)
                flcount = 4;
        if (strcmp(kind, "free-tree-full-agfl") == 0)
                flcount = 128;
        if (strcmp(kind, "free-tree-prune") == 0)
                leaves = 3;
        tree_blocks = leaves == 1 ? 0 : 2 * leaves;
        free_blocks = leaves * count + (refill ? 8 : 0);
        put32(image + 12, TREE_IMAGE_BLOCKS);
        put32(image + 84, TREE_IMAGE_BLOCKS);
        put32(image + 148, free_blocks + flcount + tree_blocks);
        image[124] = 12;
        memcpy(agf, "XAGF", 4);
        put32(agf + 4, 1);
        put32(agf + 12, TREE_IMAGE_BLOCKS);
        put32(agf + 16, 5);
        put32(agf + 20, 6);
        put32(agf + 28, leaves == 1 ? 1 : 2);
        put32(agf + 32, leaves == 1 ? 1 : 2);
        put32(agf + 40, 126);
        put32(agf + 44, (125 + flcount) % 128);
        put32(agf + 48, flcount);
        put32(agf + 52, free_blocks);
        put32(agf + 56, refill ? 9 : 1);
        put32(agf + 60, tree_blocks);
        put32(agi, XFS_AGI_MAGIC);
        put32(agi + 4, 1);
        put32(agi + 12, TREE_IMAGE_BLOCKS);
        put32(agi + 20, 7);
        free_space_tree(5, 8, "ABTB", leaves, count);
        free_space_tree(6, 8 + leaves, "ABTC", leaves, count);
        if (refill) {
                put32(image + 5 * XFS_BLOCK_SIZE + 20 + (count - 1) * 8, 9);
                put32(image + 6 * XFS_BLOCK_SIZE + 20 + (count - 1) * 8, 9);
        }
        for (unsigned i = 0; i < flcount; i++)
                put32(agfl + ((126 + i) % 128) * 4, 16 + i + (flcount == 128 ? 1560 : 0));
        if (strcmp(kind, "free-tree-merge") == 0 ||
            strcmp(kind, "free-tree-prune") == 0 ||
            strcmp(kind, "free-tree-full-agfl") == 0)
                start = 32 + count * 2 - 1;
        if (strcmp(kind, "free-tree-reserved") == 0)
                start = 8;
        if (strcmp(kind, "free-tree-key") == 0)
                put32(image + 5 * XFS_BLOCK_SIZE + 16, 33);
        if (strcmp(kind, "free-tree-sibling") == 0)
                put32(image + 9 * XFS_BLOCK_SIZE + 12, 8);

        putle32(efi, XFS_LI_EFI | (1u << 16));
        putle32(efi + 4, round_trip ? 3 : 1);
        putle32(efi + 8, 7);
        putle32(efi + 16, start);
        putle32(efi + 24, blocks);
        if (round_trip) {
                putle32(efi + 32, 31);
                putle32(efi + 40, 1);
                putle32(efi + 48, 33);
                putle32(efi + 56, 1);
        }
        p = op(p, 1, 0, efi, round_trip ? sizeof(efi) : 32);
        p = op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        record(0, 1, 0, 1, data, (unsigned)(p - data), 4);
}

static void
unlinked_image(const char *kind)
{
        unsigned char data[512] = { 0 }, sector_chunk[128];
        unsigned char *agi = image + 2 * XFS_LOG_BASIC;
        unsigned char *short_agi = agi + 16 * XFS_BLOCK_SIZE;
        unsigned char *root = image + 5 * XFS_BLOCK_SIZE;
        unsigned char *leaf = image + 6 * XFS_BLOCK_SIZE;
        unsigned char *first = image + 112 * 256;
        unsigned char *last = image + 176 * 256;
        unsigned char *p = checkpoint(data, 1, 2);
        unsigned bucket_off = XFS_AGI_UNLINK + (112 % XFS_AGI_BUCKETS) * 4;

        put32(image + 12, LARGE_IMAGE_BLOCKS);
        put32(image + 84, 16);
        put32(image + 88, 2);
        image[104] = 1;
        image[123] = 4;
        image[124] = 4;
        put32(agi, XFS_AGI_MAGIC);
        put32(agi + 4, 1);
        put32(agi + 12, 16);
        put32(agi + 16, 128);
        put32(agi + 20, 5);
        put32(agi + 24, 2);
        memset(agi + XFS_AGI_UNLINK, 0xff, XFS_AGI_BUCKETS * 4);
        memcpy(short_agi, agi, XFS_LOG_BASIC);
        put32(short_agi + 8, 1);
        put32(short_agi + 12, 8);
        memset(short_agi + 16, 0, 16);

        put32(root, XFS_IBT_MAGIC);
        put32(root + 4, (1u << 16) | 1);
        put32(root + 16, 64);
        put32(root + 16 + ((XFS_BLOCK_SIZE - 16) / 8) * 4, 6);
        put32(leaf, XFS_IBT_MAGIC);
        put32(leaf + 4, 2);
        put32(leaf + 16, 64);
        put32(leaf + 32, 128);
        memcpy(first, "IN", 2);
        memcpy(last, "IN", 2);
        first[2] = last[2] = 0x81;
        first[4] = last[4] = 2;
        first[5] = last[5] = 2;
        put32(image + 132, 128);
        put32(first + XFS_DINODE_CORE, 176);
        put32(last + XFS_DINODE_CORE, UINT32_MAX);

        if (strcmp(kind, "unlinked-cycle") == 0)
                put32(last + XFS_DINODE_CORE, 112);
        else if (strcmp(kind, "unlinked-bucket") == 0)
                put32(first + XFS_DINODE_CORE, 177);
        else if (strcmp(kind, "unlinked-free") == 0) {
                put32(leaf + 36, 1);
                put32(leaf + 40, 1u << (176 - 128 - 32));
                put32(agi + 28, 1);
        } else if (strcmp(kind, "unlinked-linked") == 0)
                put32(last + 16, 1);
        else if (strcmp(kind, "unlinked-short-ag") == 0)
                put32(short_agi + XFS_AGI_UNLINK, 128);

        /* The checkpoint publishes the bucket head into the second AGI chunk. */
        memcpy(sector_chunk, agi + 128, sizeof(sector_chunk));
        put32(sector_chunk + (bucket_off - 128), 112);
        p = buffer_format(p, 1, 2, 2, 0x3800, 2);
        p = op(p, 1, 0, sector_chunk, sizeof(sector_chunk));
        p = op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        record(0, 1, 0, 1, data, (unsigned)(p - data), 5);
}

static void
unlinked_chunks(int bmap, unsigned attr_format, int block_dir, int wrap)
{
        unsigned char data[512] = { 0 }, chunk[128];
        unsigned char *agi = image + 2 * XFS_LOG_BASIC, *agf = image + XFS_LOG_BASIC;
        unsigned char *root = image + 5 * XFS_BLOCK_SIZE;
        unsigned char *p = checkpoint(data, 1, 2);

        put32(image + 12, LARGE_IMAGE_BLOCKS);
        put32(image + 84, LARGE_IMAGE_BLOCKS);
        put32(image + 132, 128);
        put32(image + 140, 126);
        put32(image + 148, 7);
        image[104] = 1;
        image[123] = 4;
        image[124] = 5;
        memcpy(agf, "XAGF", 4);
        put32(agf + 4, 1);
        put32(agf + 12, LARGE_IMAGE_BLOCKS);
        put32(agf + 16, 6);
        put32(agf + 20, 7);
        put32(agf + 28, 1);
        put32(agf + 32, 1);
        put32(agf + 44, 127);
        put32(agf + 52, 7);
        put32(agf + 56, 7);
        put32(agi, XFS_AGI_MAGIC);
        put32(agi + 4, 1);
        put32(agi + 12, LARGE_IMAGE_BLOCKS);
        put32(agi + 16, 128);
        put32(agi + 20, 5);
        put32(agi + 24, 1);
        put32(agi + 28, 126);
        put32(agi + 32, 208);
        memset(agi + XFS_AGI_UNLINK, 0xff, 256);
        put32(root, XFS_IBT_MAGIC);
        put32(root + 4, 2);
        memset(root + 8, 0xff, 8);
        for (unsigned i = 0; i < 2; i++) {
                unsigned first = 144 + i * 64;
                unsigned char *r = root + 16 + i * 16;
                unsigned char *inode = image + first * 256;
                unsigned char *tree = image + (6 + i) * XFS_BLOCK_SIZE;

                put32(r, first);
                put32(r + 4, 63);
                memset(r + 8, 0xff, 8);
                r[15] = 0xfe;
                memcpy(inode, "IN", 2);
                inode[2] = 0x81;
                inode[4] = inode[5] = 2;
                put32(inode + XFS_DINODE_CORE, i == 0 ? 208 : UINT32_MAX);
                memcpy(tree, i == 0 ? "ABTB" : "ABTC", 4);
                put32(tree + 4, 1);
                memset(tree + 8, 0xff, 8);
                put32(tree + 16, 17);
                put32(tree + 20, 7);
        }
        if (bmap) {
                unsigned char *inode = image + 144 * 256;
                unsigned char *fork = inode + XFS_INODE_CORE;
                unsigned char *node = image + 8 * XFS_BLOCK_SIZE;

                inode[5] = 3;
                put32(inode + 68, 2);
                put32(inode + 76, 1);
                put32(fork, (1u << 16) | 1);
                put32(fork + 4 + 9 * 8 + 4, 8);
                memcpy(node, "BMAP", 4);
                put32(node + 4, 1);
                memset(node + 8, 0xff, 16);
                put32(node + 36, (17u << 21) | 1);
                put32(image + 148, 6);
                put32(agf + 52, 6);
                put32(agf + 56, 6);
                for (unsigned i = 6; i <= 7; i++) {
                        put32(image + i * XFS_BLOCK_SIZE + 16, 18);
                        put32(image + i * XFS_BLOCK_SIZE + 20, 6);
                }
        }
        if (attr_format != 0) {
                unsigned char *inode = image + 144 * 256;
                unsigned char *attr = inode + XFS_INODE_CORE + 120;
                unsigned char *node = image + 8 * XFS_BLOCK_SIZE;
                unsigned first_free = attr_format == 3 ? 19 : 18;

                inode[81] = 1;
                inode[82] = 15;
                inode[83] = attr_format;
                put32(inode + 68, attr_format == 3 ? 3 : 2);
                put32(inode + 76, 1);
                put32(inode + XFS_INODE_CORE + 12, (17u << 21) | 1);
                if (attr_format == 3) {
                        put32(attr, (1u << 16) | 1);
                        put32(attr + 24, 8);
                        memcpy(node, "BMAP", 4);
                        put32(node + 4, 1);
                        memset(node + 8, 0xff, 16);
                        put32(node + 36, (18u << 21) | 1);
                } else {
                        put32(attr + 12, (8u << 21) | 1);
                }
                put32(image + 148, 24 - first_free);
                put32(agf + 52, 24 - first_free);
                put32(agf + 56, 24 - first_free);
                for (unsigned i = 6; i <= 7; i++) {
                        put32(image + i * XFS_BLOCK_SIZE + 16, first_free);
                        put32(image + i * XFS_BLOCK_SIZE + 20, 24 - first_free);
                }
        }
        if (block_dir) {
                unsigned char *inode = image + 144 * 256;
                unsigned char *dir = image + 17 * XFS_BLOCK_SIZE;
                unsigned leaf = XFS_BLOCK_SIZE - 8 - 3 * 8;

                inode[2] = 0x41;
                put32(inode + 60, XFS_BLOCK_SIZE);
                memcpy(dir, "XD2B", 4);
                put32(dir + 4, (48u << 16) | (leaf - 48));
                put32(dir + 20, 144);
                dir[24] = 1;
                dir[25] = '.';
                dir[31] = 16;
                put32(dir + 36, 128);
                dir[40] = 2;
                memcpy(dir + 41, "..", 2);
                dir[47] = 32;
                put32(dir + 48, (0xffffu << 16) | (leaf - 48));
                dir[leaf - 1] = 48;
                /* Include a stale leaf slot left by a deleted entry. */
                put32(dir + leaf + 8, '.');
                put32(dir + leaf + 12, 2);
                put32(dir + leaf + 16, ('.' << 7) ^ '.');
                put32(dir + leaf + 20, 4);
                put32(dir + XFS_BLOCK_SIZE - 8, 3);
                put32(dir + XFS_BLOCK_SIZE - 4, 1);
        }
        memcpy(chunk, agi, sizeof(chunk));
        put32(chunk + XFS_AGI_UNLINK + 16 * 4, 144);
        p = buffer_format(p, 1, 2, 2, 0x3800, 1);
        p = op(p, 1, 0, chunk, sizeof(chunk));
        p = op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        unsigned at = 0;

        if (wrap) {
                at = RING_BLOCKS - 3;
                for (unsigned i = 0; i < at; i++)
                        put32(ring + i * XFS_LOG_BASIC, 1);
                image[100] |= 0x80;
                put32(image + 200, 2);
        }
        record(at, 1, at, 1, data, (unsigned)(p - data), 5);
}

static void
fixture_superblock(unsigned blocks)
{
        memcpy(image, "XFSB", 4);
        put32(image + 4, XFS_BLOCK_SIZE);
        put32(image + 12, blocks);
        memcpy(image + 32, uuid, sizeof(uuid));
        put32(image + 52, 1);
        put32(image + 84, blocks);
        put32(image + 88, 1);
        put32(image + 96, RING_BLOCKS * XFS_LOG_BASIC / XFS_BLOCK_SIZE);
        image[100] = 4;
        image[101] = 4;
        image[102] = 2;
        image[124] = 3;
}

static void
deep_header(unsigned char *p, const char *magic, unsigned level, unsigned count,
    uint32_t left, uint32_t right)
{
        memcpy(p, magic, 4);
        put32(p + 4, (uint32_t)level << 16 | count);
        put32(p + 8, left);
        put32(p + 12, right);
}

static void
deep_key(unsigned char *p, unsigned i, unsigned start, unsigned child)
{
        put32(p + 16 + i * 8, start);
        put32(p + 20 + i * 8, 1);
        put32(p + 2736 + i * 4, child);
}

static void
deep_space_tree(unsigned root, unsigned internal, unsigned first_leaf,
    const char *magic, int shrink)
{
        unsigned per_leaf = shrink ? 255 : 510;
        unsigned char *top = image + root * XFS_BLOCK_SIZE;

        deep_header(top, magic, shrink ? 2 : 1, shrink ? 2 : 340,
            UINT32_MAX, UINT32_MAX);
        if (shrink) {
                for (unsigned i = 0; i < 2; i++) {
                        unsigned char *node = image + (internal + i) * XFS_BLOCK_SIZE;

                        deep_header(node, magic, 1, 170,
                            i == 0 ? UINT32_MAX : internal,
                            i == 0 ? internal + 1 : UINT32_MAX);
                        deep_key(top, i, 4096 + i * 170 * per_leaf * 2, internal + i);
                }
        }
        for (unsigned i = 0; i < 340; i++) {
                unsigned agb = first_leaf + i;
                unsigned start = 4096 + i * per_leaf * 2;
                unsigned char *leaf = image + agb * XFS_BLOCK_SIZE;

                if (shrink)
                        deep_key(image + (internal + i / 170) * XFS_BLOCK_SIZE,
                            i % 170, start, agb);
                else
                        deep_key(top, i, start, agb);
                deep_header(leaf, magic, 0, per_leaf, i == 0 ? UINT32_MAX : agb - 1,
                    i == 339 ? UINT32_MAX : agb + 1);
                for (unsigned j = 0; j < per_leaf; j++) {
                        put32(leaf + 16 + j * 8, start + j * 2);
                        put32(leaf + 20 + j * 8, !shrink && i == 339 &&
                            j + 1 == per_leaf ? 9 : 1);
                }
        }
}

/* Sparse backing keeps the third-level occupancy tests small on the host. */
static void
free_deep_image(const char *path, int shrink)
{
        enum { AG_BLOCKS = 352000 };
        size_t size = (size_t)AG_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char data[512] = { 0 }, efi[48] = { 0 };
        unsigned char *agf, *agi, *agfl, *p;
        unsigned count = shrink ? 340 * 255 : 340 * 510 + 8;
        unsigned flcount = shrink ? 0 : 2;
        unsigned tree_blocks = shrink ? 684 : 680;
        FILE *file = fopen(path, "w+b");

        if (file == NULL || ftruncate(fileno(file), (off_t)size) != 0)
                err(1, "%s", path);
        image = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fileno(file), 0);
        if (image == MAP_FAILED)
                err(1, "%s", path);
        ring = image + XFS_BLOCK_SIZE;
        fixture_superblock(AG_BLOCKS);
        image[124] = 19;
        put32(image + 148, count + flcount + tree_blocks);
        agf = image + XFS_LOG_BASIC;
        agi = agf + XFS_LOG_BASIC;
        agfl = agi + XFS_LOG_BASIC;
        memcpy(agf, "XAGF", 4);
        put32(agf + 4, 1);
        put32(agf + 12, AG_BLOCKS);
        put32(agf + 16, 5);
        put32(agf + 20, 6);
        put32(agf + 28, shrink ? 3 : 2);
        put32(agf + 32, shrink ? 3 : 2);
        put32(agf + 40, 126);
        put32(agf + 44, 125 + flcount);
        put32(agf + 48, flcount);
        put32(agf + 52, count);
        put32(agf + 56, shrink ? 1 : 9);
        put32(agf + 60, tree_blocks);
        if (!shrink) {
                put32(agfl + 126 * 4, 16);
                put32(agfl + 127 * 4, 17);
        }
        put32(agi, XFS_AGI_MAGIC);
        put32(agi + 4, 1);
        put32(agi + 12, AG_BLOCKS);
        put32(agi + 20, 7);
        deep_space_tree(5, 8, 32, "ABTB", shrink);
        deep_space_tree(6, 10, 512, "ABTC", shrink);

        putle32(efi, XFS_LI_EFI | (1u << 16));
        putle32(efi + 4, 2);
        putle32(efi + 8, 7);
        putle32(efi + 16, shrink ? 4097 : 4094);
        putle32(efi + 24, 1);
        putle32(efi + 32, shrink ? 4099 : 4095);
        putle32(efi + 40, 1);
        p = checkpoint(data, 1, 1);
        p = op(p, 1, 0, efi, sizeof(efi));
        p = op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        record(0, 1, 0, 1, data, (unsigned)(p - data), 4);
        if (munmap(image, size) != 0 || fclose(file) != 0)
                err(1, "%s", path);
}

static void
emit_record(unsigned slots, uint64_t lsn, const unsigned char *record, unsigned blocks)
{
        unsigned start = (uint32_t)lsn;

        for (unsigned i = 0; i < blocks; i++)
                memcpy(ring + ((start + i) % slots) * XFS_LOG_BASIC,
                    record + i * XFS_LOG_BASIC, XFS_LOG_BASIC);
}

static unsigned
encoded_checkpoint_image(const char *kind)
{
        static unsigned char record[80 * XFS_LOG_BASIC], bytes[72 * XFS_LOG_BASIC];
        unsigned char clean[XFS_LOG_MAXHDR + XFS_BLOCK_SIZE];
        unsigned char efi[28] = { 0 }, efd[32], buf[64];
        struct xfs_log_extent_item item;
        struct xfs_log_recovery_records reservation;
        int extended = strcmp(kind, "encoded-extended") == 0;
        int publish = strcmp(kind, "encoded-clean") == 0;
        int native = strcmp(kind, "native-dirty") == 0;
        unsigned slots = extended ? 128 : RING_BLOCKS;
        unsigned ss = extended ? 4096 : 512, sectors = extended ? 72 : 1;
        unsigned volume = extended ? 40 : IMAGE_BLOCKS;
        unsigned target = extended ? 168 : 48;
        uint64_t cycle = UINT64_C(1) << 32;
        uint64_t head = cycle | (extended ? 120 : 31);
        uint64_t tail = head - (extended ? 8 : 2);
        struct xfs_log_emit emit = {
                .uuid = uuid, .lsn = tail, .tail = tail, .previous = UINT64_MAX,
                .ring_blocks = slots, .alignment = ss, .size = extended ? 65536 : 32768,
                .format = native ? XFS_LOG_BELKA_LE : 0
        };
        struct xfs_log_vector before = { efi, sizeof(efi) };
        struct xfs_log_vector vectors[] = {
                { buf, 0 }, { bytes, sectors * XFS_LOG_BASIC }, { efd, sizeof(efd) }
        };

        fixture_superblock(volume);
        put32(image + 96, slots / (XFS_BLOCK_SIZE / XFS_LOG_BASIC));
        image[102] = (unsigned char)(ss >> 8);
        image[103] = (unsigned char)ss;
        image[124] = extended ? 6 : 3;
        if (native) {
                put32(image, XFS_SB_BELKA);
                unsigned version = 4 | XFS_V4_LOGV2 | XFS_V4_DIRV2 |
                    XFS_V4_NLINK | XFS_V4_ALIGN;

                image[100] = (unsigned char)(version >> 8);
                image[101] = (unsigned char)version;
                image[104] = 1;
                image[107] = 16;
                image[120] = 12;
                image[121] = 9;
                image[122] = 8;
                image[123] = 4;
        }
        for (unsigned i = 0; i < slots; i++)
                put32(ring + i * XFS_LOG_BASIC, 1);

        putle32(efi, XFS_LI_EFI | (1u << 16));
        putle32(efi + 4, 1);
        putle32(efi + 8, 0xdeadbeef);
        putle32(efi + 12, 0x12345678);
        putle32(efi + 16, extended ? 32 : 7);
        putle32(efi + 24, 1);
        int count = xfs_log_encode_checkpoint(record, sizeof(record), &emit, 11, &before, 1);

        if (count < 0 || tail + (unsigned)count != head ||
            xfs_log_extent_decode(efi, sizeof(efi), &item) != 0 ||
            xfs_log_encode_efd(efd, sizeof(efd), &item) != (int)sizeof(efd))
                abort();
        emit_record(slots, tail, record, (unsigned)count);
        count = xfs_log_encode_full_buffer(buf, sizeof(buf), target, sectors, 0);
        if (count < 0)
                abort();
        vectors[0].length = (size_t)count;
        memset(bytes, 'r', vectors[1].length);
        emit.lsn = head;
        emit.previous = tail;
        if (xfs_log_encode_recovery(record, sizeof(record), clean, sizeof(clean),
            &emit, 12, vectors, 3, &reservation) != 0)
                abort();
        emit_record(slots, head, record, reservation.checkpoint_blocks);
        if (publish) {
                memcpy(image + target * XFS_LOG_BASIC, bytes, vectors[1].length);
                emit_record(slots, reservation.clean_lsn, clean, reservation.clean_blocks);
        }

        /* The checkpoint alone fits, but the clean marker would overwrite the tail. */
        emit.tail = head - (slots - reservation.checkpoint_blocks);
        if (xfs_log_encode_recovery(record, sizeof(record), clean, sizeof(clean),
            &emit, 12, vectors, 3, &reservation) == 0)
                abort();
        vectors[2].length--;
        if (xfs_log_encode_checkpoint(record, sizeof(record), &emit, 12, vectors, 3) >= 0)
                abort();
        return volume;
}

int
main(int argc, char **argv)
{
        FILE *out;
        unsigned image_blocks = IMAGE_BLOCKS;

        if (argc != 3)
                errx(1, "usage: xfs-log-fixture output fixture");
        if (strcmp(argv[2], "free-deep-grow") == 0 ||
            strcmp(argv[2], "free-deep-shrink") == 0) {
                free_deep_image(argv[1], strcmp(argv[2], "free-deep-shrink") == 0);
                return 0;
        }
        fixture_superblock(image_blocks);

        if (strcmp(argv[2], "encoded-checkpoint") == 0 ||
            strcmp(argv[2], "encoded-extended") == 0 ||
            strcmp(argv[2], "native-dirty") == 0 ||
            strcmp(argv[2], "encoded-clean") == 0) {
                image_blocks = encoded_checkpoint_image(argv[2]);
        } else if (strcmp(argv[2], "clean") == 0) {
                unsigned char payload[20] = { [8] = XFS_LOG_CLIENT,
                        [9] = XFS_LOG_UNMOUNT, [12] = 0x6e, [13] = 0x55 };
                record(0, 1, 0, 1, payload, sizeof(payload), 1);
        } else if (strcmp(argv[2], "native-tag-on-stock") == 0) {
                if (xfs_log_encode_native_clean(ring, XFS_BLOCK_SIZE, uuid, XFS_LOG_BASIC,
                    RING_BLOCKS, 32768) < 0)
                        abort();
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
        } else if (strcmp(argv[2], "free-eager") == 0 ||
            strcmp(argv[2], "free-lazy") == 0 ||
            strcmp(argv[2], "free-overlap") == 0 ||
            strcmp(argv[2], "free-reserved") == 0 ||
            strcmp(argv[2], "free-bad-tree") == 0) {
                extent_free_image(argv[2]);
                image_blocks = LARGE_IMAGE_BLOCKS;
        } else if (strcmp(argv[2], "free-multilevel") == 0 ||
            strcmp(argv[2], "free-root-split") == 0 ||
            strcmp(argv[2], "free-root-refill") == 0 ||
            strcmp(argv[2], "free-root-round-trip") == 0 ||
            strcmp(argv[2], "free-tree-merge") == 0 ||
            strcmp(argv[2], "free-tree-prune") == 0 ||
            strcmp(argv[2], "free-tree-grow") == 0 ||
            strcmp(argv[2], "free-tree-full-agfl") == 0 ||
            strcmp(argv[2], "free-tree-singleton") == 0 ||
            strcmp(argv[2], "free-tree-reserved") == 0 ||
            strcmp(argv[2], "free-tree-key") == 0 ||
            strcmp(argv[2], "free-tree-sibling") == 0) {
                free_multilevel_image(argv[2]);
                image_blocks = TREE_IMAGE_BLOCKS;
        } else if (strcmp(argv[2], "efi-matched") == 0 ||
            strcmp(argv[2], "efi-pending") == 0 ||
            strcmp(argv[2], "efi-done-only") == 0 ||
            strcmp(argv[2], "efi-duplicate") == 0 ||
            strcmp(argv[2], "efi-range") == 0 ||
            strcmp(argv[2], "efi-size") == 0 ||
            strcmp(argv[2], "efi-reuse") == 0) {
                extent_intents(argv[2]);
        } else if (strcmp(argv[2], "unlinked-chunks") == 0 ||
            strcmp(argv[2], "unlinked-bmap") == 0 ||
            strcmp(argv[2], "unlinked-attr-extents") == 0 ||
            strcmp(argv[2], "unlinked-attr-btree") == 0 ||
            strcmp(argv[2], "unlinked-block-dir") == 0 ||
            strcmp(argv[2], "unlinked-chunks-wrap") == 0) {
                unsigned attr_format = 0;

                int block_dir = strcmp(argv[2], "unlinked-block-dir") == 0;

                if (block_dir || strcmp(argv[2], "unlinked-attr-extents") == 0)
                        attr_format = 2;
                if (strcmp(argv[2], "unlinked-attr-btree") == 0)
                        attr_format = 3;
                unlinked_chunks(strcmp(argv[2], "unlinked-bmap") == 0, attr_format,
                    block_dir, strcmp(argv[2], "unlinked-chunks-wrap") == 0);
                image_blocks = LARGE_IMAGE_BLOCKS;
        } else if (strcmp(argv[2], "unlinked") == 0 ||
            strcmp(argv[2], "unlinked-cycle") == 0 ||
            strcmp(argv[2], "unlinked-bucket") == 0 ||
            strcmp(argv[2], "unlinked-free") == 0 ||
            strcmp(argv[2], "unlinked-linked") == 0 ||
            strcmp(argv[2], "unlinked-short-ag") == 0) {
                unlinked_image(argv[2]);
                image_blocks = LARGE_IMAGE_BLOCKS;
        } else if (strcmp(argv[2], "inode-links") == 0 ||
            strcmp(argv[2], "inode-links-cancel") == 0 ||
            strcmp(argv[2], "inode-links-home") == 0 ||
            strcmp(argv[2], "inode-links-zero") == 0) {
                inode_links(argv[2]);
        } else if (strcmp(argv[2], "inode-mixed") == 0 ||
            strcmp(argv[2], "inode-allocated") == 0 ||
            strcmp(argv[2], "inode-stale") == 0 ||
            strcmp(argv[2], "inode-wrap") == 0 ||
            strcmp(argv[2], "inode-cancel") == 0 ||
            strcmp(argv[2], "inode-extents") == 0 ||
            strcmp(argv[2], "inode-btree") == 0 ||
            strcmp(argv[2], "inode-btree-order") == 0 ||
            strcmp(argv[2], "inode-btree-target") == 0 ||
            strcmp(argv[2], "inode-target") == 0) {
                inode_checkpoint(argv[2]);
        } else if (strcmp(argv[2], "bitmap") == 0 ||
            strcmp(argv[2], "target") == 0 ||
            strcmp(argv[2], "unsupported") == 0) {
                invalid_buffer(argv[2]);
        } else {
                errx(1, "unknown fixture %s", argv[2]);
        }
        out = fopen(argv[1], "wb");
        if (out == NULL || fwrite(image, XFS_BLOCK_SIZE, image_blocks, out) !=
            image_blocks ||
            fclose(out) != 0)
                err(1, "%s", argv[1]);
        return 0;
}
