/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-08
 * SPDX-License-Identifier: MIT
 */

/* Create a sparse, empty Belka native XFS image. */
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "fs/xfs/xfs_format.h"

#define AG_COUNT        4
#define LOG_AG          2
#define LOG_BLOCKS      2048
#define INODE_SIZE      256
#define INODES          64
#define INODE_BLOCKS    (INODES * INODE_SIZE / XFS_BLOCK_SIZE)
#define BASIC_PER_BLOCK (XFS_BLOCK_SIZE / XFS_LOG_BASIC)

struct layout {
        uint32_t agblocks, bno, cnt, ibt, freelist, chunk, log;
        unsigned sector, shift;
        uint64_t stamp;
        unsigned char uuid[16];
};

static char *temporary;

static void
remove_temporary(void)
{
        if (temporary != NULL)
                (void)unlink(temporary);
}

static void
put16(unsigned char *p, uint16_t v)
{
        p[0] = (unsigned char)(v >> 8);
        p[1] = (unsigned char)v;
}

static void
put32(unsigned char *p, uint32_t v)
{
        put16(p, (uint16_t)(v >> 16));
        put16(p + 2, (uint16_t)v);
}

static void
put64(unsigned char *p, uint64_t v)
{
        put32(p, (uint32_t)(v >> 32));
        put32(p + 4, (uint32_t)v);
}

static void
write_at(int fd, const unsigned char *p, size_t len, uint64_t offset)
{
        while (len != 0) {
                ssize_t n = pwrite(fd, p, len, (off_t)offset);

                if (n < 0 && errno == EINTR)
                        continue;
                if (n <= 0)
                        err(1, "write image at byte %" PRIu64, offset);
                p += n;
                len -= (size_t)n;
                offset += (uint64_t)n;
        }
}

static void
make_uuid(unsigned char *uuid)
{
        int fd = open("/dev/urandom", O_RDONLY);
        size_t done = 0;

        if (fd < 0)
                err(1, "/dev/urandom");
        while (done < 16) {
                ssize_t n = read(fd, uuid + done, 16 - done);

                if (n < 0 && errno == EINTR)
                        continue;
                if (n <= 0)
                        errx(1, "cannot read random volume identifier");
                done += (size_t)n;
        }
        close(fd);
        uuid[6] = (uuid[6] & 0x0f) | 0x40;
        uuid[8] = (uuid[8] & 0x3f) | 0x80;
}

static void
superblock(unsigned char *sb, const struct layout *g)
{
        uint64_t root = (uint64_t)g->chunk * (XFS_BLOCK_SIZE / INODE_SIZE);
        uint64_t blocks = (uint64_t)g->agblocks * AG_COUNT;
        unsigned version = 4 | XFS_V4_NLINK | XFS_V4_ALIGN | XFS_V4_LOGV2 |
            XFS_V4_DIRV2 | XFS_V4_MOREBITS;

        if (g->sector == 4096)
                version |= XFS_V4_SECTOR;
        put32(sb, XFS_SB_BELKA);
        put32(sb + 4, XFS_BLOCK_SIZE);
        put64(sb + 8, blocks);
        memcpy(sb + 32, g->uuid, 16);
        put64(sb + 48, ((uint64_t)LOG_AG << g->shift) | g->log);
        put64(sb + 56, root);
        put64(sb + 64, root + 1);
        put64(sb + 72, root + 2);
        put32(sb + 80, 1);
        put32(sb + 84, g->agblocks);
        put32(sb + 88, AG_COUNT);
        put32(sb + 96, LOG_BLOCKS);
        put16(sb + 100, (uint16_t)version);
        put16(sb + 102, (uint16_t)g->sector);
        put16(sb + 104, INODE_SIZE);
        put16(sb + 106, XFS_BLOCK_SIZE / INODE_SIZE);
        sb[120] = 12;
        sb[121] = g->sector == 4096 ? 12 : 9;
        sb[122] = 8;
        sb[123] = 4;
        sb[124] = (unsigned char)g->shift;
        sb[127] = 25;
        put64(sb + 128, INODES);
        put64(sb + 136, INODES - 3);
        put64(sb + 144, blocks - AG_COUNT * g->freelist -
            INODE_BLOCKS - LOG_BLOCKS);
        put64(sb + 160, UINT64_MAX);
        put64(sb + 168, UINT64_MAX);
        put32(sb + 180, 2);
        put32(sb + 196, g->sector);
        put32(sb + 200, XFS_V4_FTYPE);
        put32(sb + 204, XFS_V4_FTYPE);
}

static void
tree_leaf(unsigned char *p, uint32_t magic, unsigned count)
{
        memset(p, 0, XFS_BLOCK_SIZE);
        put32(p, magic);
        put16(p + 6, (uint16_t)count);
        put32(p + 8, UINT32_MAX);
        put32(p + 12, UINT32_MAX);
}

static void
format_group(int fd, const struct layout *g, unsigned ag)
{
        unsigned char headers[4 * XFS_BLOCK_SIZE] = { 0 };
        unsigned char tree[XFS_BLOCK_SIZE];
        unsigned char *agf = headers + g->sector;
        unsigned char *agi = agf + g->sector;
        unsigned char *agfl = agi + g->sector;
        uint64_t base = (uint64_t)ag * g->agblocks * XFS_BLOCK_SIZE;
        uint32_t reserve_end = ag == 0 ? g->chunk : g->log;
        uint32_t first = ag == 0 ? g->chunk + INODE_BLOCKS :
            ag == LOG_AG ? g->log + LOG_BLOCKS : reserve_end;
        unsigned reserve = reserve_end - g->freelist;

        superblock(headers, g);
        put32(agf, 0x58414746u);
        put32(agf + 4, 1);
        put32(agf + 8, ag);
        put32(agf + 12, g->agblocks);
        put32(agf + 16, g->bno);
        put32(agf + 20, g->cnt);
        put32(agf + 28, 1);
        put32(agf + 32, 1);
        put32(agf + 44, reserve - 1);
        put32(agf + 48, reserve);
        put32(agf + 52, g->agblocks - first);
        put32(agf + 56, g->agblocks - first);
        put32(agi, XFS_AGI_MAGIC);
        put32(agi + 4, 1);
        put32(agi + 8, ag);
        put32(agi + 12, g->agblocks);
        put32(agi + 16, ag == 0 ? INODES : 0);
        put32(agi + 20, g->ibt);
        put32(agi + 24, 1);
        put32(agi + 28, ag == 0 ? INODES - 3 : 0);
        put32(agi + 32, ag == 0 ? g->chunk * (XFS_BLOCK_SIZE / INODE_SIZE) :
            UINT32_MAX);
        put32(agi + 36, UINT32_MAX);
        memset(agi + XFS_AGI_UNLINK, 0xff, XFS_AGI_BUCKETS * 4);
        memset(agfl, 0xff, g->sector);
        for (unsigned i = 0; i < reserve; i++)
                put32(agfl + 4 * i, g->freelist + i);
        write_at(fd, headers, 4 * g->sector, base);

        tree_leaf(tree, 0x41425442u, 1);
        put32(tree + 16, first);
        put32(tree + 20, g->agblocks - first);
        write_at(fd, tree, sizeof(tree), base + g->bno * XFS_BLOCK_SIZE);
        put32(tree, 0x41425443u);
        write_at(fd, tree, sizeof(tree), base + g->cnt * XFS_BLOCK_SIZE);
        tree_leaf(tree, XFS_IBT_MAGIC, ag == 0);
        if (ag == 0) {
                put32(tree + 16, g->chunk * (XFS_BLOCK_SIZE / INODE_SIZE));
                put32(tree + 20, INODES - 3);
                put64(tree + 24, UINT64_MAX - 7);
        }
        write_at(fd, tree, sizeof(tree), base + g->ibt * XFS_BLOCK_SIZE);
}

static void
format_root(int fd, const struct layout *g)
{
        unsigned char chunk[INODES * INODE_SIZE] = { 0 };

        for (unsigned i = 0; i < INODES; i++) {
                unsigned char *inode = chunk + i * INODE_SIZE;

                put16(inode, XFS_INODE_MAGIC);
                inode[4] = 2;
                put32(inode + 92, 1 + i);
                put32(inode + XFS_DINODE_CORE, UINT32_MAX);
                if (i >= 3)
                        continue;
                put16(inode + 2, i == 0 ? 0040755 : 0100600);
                inode[5] = i == 0 ? 1 : 2;
                inode[83] = 2;
                put32(inode + 16, i == 0 ? 2 : 1);
                for (unsigned j = 32; j < 56; j += 8)
                        put64(inode + j, g->stamp);
        }
        put64(chunk + 56, 6);
        put32(chunk + XFS_INODE_CORE + 2, g->chunk * (XFS_BLOCK_SIZE / INODE_SIZE));
        write_at(fd, chunk, sizeof(chunk), g->chunk * XFS_BLOCK_SIZE);
}

static void
format_image(int fd, const struct layout *g)
{
        unsigned char log[XFS_LOG_MAXHDR + XFS_BLOCK_SIZE];
        uint64_t log_block = (uint64_t)LOG_AG * g->agblocks + g->log;
        int n = xfs_log_encode_native_clean(log, sizeof(log), g->uuid,
            g->sector, LOG_BLOCKS * BASIC_PER_BLOCK, 32768);

        if (n < 0)
                errx(1, "cannot encode initial journal");
        for (unsigned i = 0; i < AG_COUNT; i++)
                format_group(fd, g, i);
        format_root(fd, g);
        write_at(fd, log, (size_t)n * XFS_LOG_BASIC, log_block * XFS_BLOCK_SIZE);
}

int
main(int argc, char **argv)
{
        struct layout g = { .sector = 512 };
        struct timespec now;
        unsigned long mib = 256;
        int opt, fd;

        while ((opt = getopt(argc, argv, "s:m:")) != -1) {
                char *end;
                unsigned long n = strtoul(optarg, &end, 10);

                if (*optarg == '\0' || *end != '\0' || optarg[0] == '-')
                        break;
                if (opt == 's' && (n == 512 || n == 4096))
                        g.sector = (unsigned)n;
                else if (opt == 'm' && n >= 64 && n <= 1048576 && n % AG_COUNT == 0)
                        mib = n;
                else
                        break;
        }
        if (opt != -1 || argc - optind != 1)
                errx(1, "usage: mkfs-blkx [-s 512|4096] [-m MiB] new-image");
        g.agblocks = (uint32_t)(mib / AG_COUNT * 256);
        while ((UINT64_C(1) << g.shift) < g.agblocks)
                g.shift++;
        g.bno = (4 * g.sector + XFS_BLOCK_SIZE - 1) / XFS_BLOCK_SIZE;
        g.cnt = g.bno + 1;
        g.ibt = g.cnt + 1;
        g.freelist = g.ibt + 1;
        g.log = g.freelist + 4;
        g.chunk = (g.log + INODE_BLOCKS - 1) / INODE_BLOCKS * INODE_BLOCKS;
        if (clock_gettime(CLOCK_REALTIME, &now) != 0)
                err(1, "read clock");
        if (xfs_native_time_pack(now.tv_sec, now.tv_nsec, &g.stamp) != 0)
                errx(1, "clock is outside the Belka native timestamp range");
        make_uuid(g.uuid);

        const char *path = argv[optind];
        char *temp = malloc(strlen(path) + sizeof(".blkx.XXXXXX"));

        if (temp == NULL)
                err(1, "allocate output pathname");
        sprintf(temp, "%s.blkx.XXXXXX", path);
        if (atexit(remove_temporary) != 0)
                errx(1, "cannot register temporary-file cleanup");
        fd = mkstemp(temp);
        if (fd < 0)
                err(1, "%s", temp);
        temporary = temp;
        if (ftruncate(fd, (off_t)mib * 1024 * 1024) != 0)
                err(1, "size image");
        format_image(fd, &g);
        if (fsync(fd) != 0 || close(fd) != 0)
                err(1, "flush image");
        /* Publish the completed image without replacing any existing path. */
        if (link(temp, path) != 0)
                err(1, "%s", path);
        return 0;
}
