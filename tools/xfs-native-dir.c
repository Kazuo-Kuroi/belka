/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-08
 * SPDX-License-Identifier: MIT
 */

/* Verify native directory entries, lookup indexes and namespace connectivity. */
#include <err.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "xfs-log-replay.h"
#include "xfs-native-check.h"

#define DIR_BLOCK  0x58443242u
#define DIR_DATA   0x58443244u
#define DIR_FREE   0x58443246u
#define DIR_LEAF1  0xd2f1u
#define DIR_LEAFN  0xd2ffu
#define DIR_NODE   0xfebeu
#define DIR_HEADER 16
#define DIR_DEPTH  5
#define DIR_SPACE  (UINT64_C(1) << 35)
#define INDEX_LBN  (DIR_SPACE / XFS_BLOCK_SIZE)

struct dir_entry {
        const unsigned char *name;
        uint32_t address, hash;
        unsigned length, indexed;
};

struct directory {
        struct native_catalog *catalog;
        struct native_file *file;
        struct native_dir_block *blocks;
        struct dir_entry *entries;
        size_t nblocks, count, capacity;
        unsigned dot, dotdot;
        uint32_t prev[DIR_DEPTH], next[DIR_DEPTH];
        uint32_t last_hash;
};

static struct native_file *
find_file(const struct native_catalog *cat, uint64_t ino)
{
        size_t low = 0, high = cat->count;

        while (low < high) {
                size_t mid = low + (high - low) / 2;

                if (cat->files[mid].ino < ino)
                        low = mid + 1;
                else
                        high = mid;
        }
        return low < cat->count && cat->files[low].ino == ino ? &cat->files[low] : NULL;
}

static int
is_internal(const struct native_catalog *cat, uint64_t ino)
{
        for (unsigned i = 0; i < sizeof(cat->internal) / sizeof(cat->internal[0]); i++)
                if (cat->internal[i] == ino)
                        return 1;
        return 0;
}

static void
bad_dir(const struct directory *d, const char *reason)
{
        errx(1, "directory inode %" PRIu64 ": %s", d->file->ino, reason);
}

static void
reference(struct directory *d, uint64_t ino, const unsigned char *name,
    unsigned len, unsigned ftype, uint32_t address)
{
        static const unsigned types[] = {
                0, 0100000, 0040000, 0020000, 0060000, 0010000, 0140000, 0120000
        };
        struct native_file *target = find_file(d->catalog, ino);
        uint32_t hash = 0;

        if (target == NULL || is_internal(d->catalog, ino))
                errx(1, "directory inode %" PRIu64 " references invalid inode %" PRIu64,
                    d->file->ino, ino);
        if (ftype >= sizeof(types) / sizeof(types[0]) ||
            (ftype != 0 && native_type(target) != types[ftype]))
                bad_dir(d, "file type disagrees with the referenced inode");
        if (len == 0 || memchr(name, 0, len) != NULL || memchr(name, '/', len) != NULL)
                bad_dir(d, "invalid entry name");

        if (len == 1 && name[0] == '.') {
                if (d->dot++ || target != d->file)
                        bad_dir(d, "invalid dot entry");
        } else if (len == 2 && name[0] == '.' && name[1] == '.') {
                if (d->dotdot++ || native_type(target) != NATIVE_DIR_TYPE)
                        bad_dir(d, "invalid dot-dot entry");
                d->file->parent = ino;
        } else if (native_type(target) == NATIVE_DIR_TYPE) {
                if (ino == d->catalog->root || target->named_by != 0)
                        bad_dir(d, "directory has multiple parents or names the root");
                target->named_by = d->file->ino;
        }
        target->links++;
        for (unsigned i = 0; i < len; i++)
                hash = name[i] ^ (hash << 7 | hash >> 25);
        if (d->count == d->capacity)
                d->entries = xfs_check_grow(d->entries, &d->capacity, sizeof(*d->entries));
        d->entries[d->count++] = (struct dir_entry){
                .name = name, .length = len, .address = address, .hash = hash
        };
}

static void
short_directory(struct directory *d, const unsigned char *p, size_t size)
{
        unsigned width, cursor, high, last = 0;
        uint64_t parent;

        if (size < 6)
                bad_dir(d, "truncated short-form header");
        width = p[1] ? 8 : 4;
        cursor = 2 + width;
        if (size < cursor || p[1] > p[0] + 1u)
                bad_dir(d, "invalid short-form inode width");
        parent = width == 8 ? xfs_be64(p + 2) : xfs_be32(p + 2);
        high = parent > UINT32_MAX;
        reference(d, d->file->ino, (const unsigned char *)".", 1, 2, 0);
        reference(d, parent, (const unsigned char *)"..", 2, 2, 0);
        for (unsigned i = 0; i < p[0]; i++) {
                const unsigned char *entry = p + cursor;
                unsigned len, bytes, offset, type;
                uint64_t ino;

                if (size - cursor < 3)
                        bad_dir(d, "truncated short-form entry");
                len = entry[0];
                offset = xfs_be16(entry + 1);
                bytes = 3 + len + d->catalog->ftype + width;
                if (bytes > size - cursor || offset < 48 || offset % 8 || offset < last)
                        bad_dir(d, "invalid short-form entry bounds");
                last = offset + ((11 + len + d->catalog->ftype + 7) & ~7u);
                if (last > XFS_BLOCK_SIZE)
                        bad_dir(d, "short-form entry exceeds the data block");
                ino = width == 8 ? xfs_be64(entry + bytes - width) :
                    xfs_be32(entry + bytes - width);
                high += ino > UINT32_MAX;
                type = d->catalog->ftype ? entry[3 + len] : 0;
                reference(d, ino, entry + 3, len, type, 0);
                cursor += bytes;
        }
        if (cursor != size || high != p[1])
                bad_dir(d, "short-form entry count or inode width disagrees with the data");
}

static void
data_entries(struct directory *d, const unsigned char *p, uint64_t logical,
    unsigned end)
{
        for (unsigned at = DIR_HEADER; at < end;) {
                unsigned bytes, len = 0;

                if (end - at < 8)
                        bad_dir(d, "truncated data record");
                if (xfs_be16(p + at) == UINT16_MAX) {
                        bytes = xfs_be16(p + at + 2);
                } else {
                        if (end - at < 16 || p[at + 8] == 0)
                                bad_dir(d, "truncated or empty data entry");
                        len = p[at + 8];
                        bytes = (11 + len + d->catalog->ftype + 7) & ~7u;
                }
                if (bytes < 8 || bytes % 8 || bytes > end - at ||
                    xfs_be16(p + at + bytes - 2) != at)
                        bad_dir(d, "invalid data record length or tag");
                if (len != 0) {
                        unsigned type = d->catalog->ftype ? p[at + 9 + len] : 0;
                        uint32_t address = (uint32_t)((logical * XFS_BLOCK_SIZE + at) / 8);

                        reference(d, xfs_be64(p + at), p + at + 9, len, type, address);
                }
                at += bytes;
        }
}

static int
by_address(const void *a, const void *b)
{
        const struct dir_entry *left = a, *right = b;

        return (left->address > right->address) - (left->address < right->address);
}

static uint32_t
check_leaf(struct directory *d, const unsigned char *p, unsigned count, unsigned stale)
{
        uint32_t last = 0;
        unsigned unused = 0;

        for (unsigned i = 0; i < count; i++, p += 8) {
                uint32_t hash = xfs_be32(p), address = xfs_be32(p + 4);
                struct dir_entry key = { .address = address };

                if (hash < last || hash < d->last_hash)
                        bad_dir(d, "unordered index hashes");
                last = hash;
                if (address == 0) {
                        unused++;
                        continue;
                }
                if (d->count == 0)
                        bad_dir(d, "index references an empty data region");

                struct dir_entry *entry = bsearch(&key, d->entries, d->count,
                    sizeof(*entry), by_address);

                if (entry == NULL || entry->indexed || entry->hash != hash)
                        bad_dir(d, "index does not match its live data entry");
                entry->indexed = 1;
        }
        if (unused != stale)
                bad_dir(d, "incorrect stale-entry count");
        if (count != 0)
                d->last_hash = last;
        return last;
}

static struct native_dir_block *
find_block(struct directory *d, uint64_t logical)
{
        size_t low = 0, high = d->nblocks;

        while (low < high) {
                size_t mid = low + (high - low) / 2;

                if (d->blocks[mid].logical < logical)
                        low = mid + 1;
                else
                        high = mid;
        }
        return low < d->nblocks && d->blocks[low].logical == logical ?
            &d->blocks[low] : NULL;
}

static uint32_t
check_index(struct directory *d, uint32_t logical, unsigned level, int root)
{
        struct native_dir_block *b = find_block(d, logical);
        unsigned capacity = (XFS_BLOCK_SIZE - DIR_HEADER) / 8;
        uint32_t last = 0;

        if (logical < INDEX_LBN || logical >= 2 * INDEX_LBN || b == NULL || b->indexed)
                bad_dir(d, "invalid or repeated index block");
        b->indexed = 1;

        const unsigned char *p = b->data;
        unsigned magic = xfs_be16(p + 8), count = xfs_be16(p + 12);
        uint32_t right = xfs_be32(p), back = xfs_be32(p + 4);

        if (back != d->prev[level] || (back != 0 && d->next[level] != logical))
                bad_dir(d, "broken index sibling links");
        d->prev[level] = logical;
        d->next[level] = right;
        if (level == 0) {
                if (root) {
                        uint32_t best = xfs_be32(p + XFS_BLOCK_SIZE - 4);

                        if (magic != DIR_LEAF1 || best > (XFS_BLOCK_SIZE - DIR_HEADER - 4) / 2)
                                bad_dir(d, "invalid single-leaf index");
                        capacity = (XFS_BLOCK_SIZE - DIR_HEADER - 4 - best * 2) / 8;
                } else if (magic != DIR_LEAFN) {
                        bad_dir(d, "invalid node-directory leaf");
                }
                if (count > capacity)
                        bad_dir(d, "leaf index entries exceed the block");
                return check_leaf(d, p + DIR_HEADER, count, xfs_be16(p + 14));
        }
        if (magic != DIR_NODE || xfs_be16(p + 14) != level || count == 0 || count > capacity)
                bad_dir(d, "invalid node index");
        for (unsigned i = 0; i < count; i++) {
                const unsigned char *e = p + DIR_HEADER + i * 8;
                uint32_t hash = xfs_be32(e);

                if (hash < last || check_index(d, xfs_be32(e + 4), level - 1, 0) != hash)
                        bad_dir(d, "incorrect node hash bound");
                last = hash;
        }
        return last;
}

static void
mapped_directory(struct directory *d, uint64_t size)
{
        const unsigned char *first;

        if (size == 0 || size > DIR_SPACE || size % XFS_BLOCK_SIZE ||
            d->nblocks == 0 || d->blocks[0].logical != 0)
                bad_dir(d, "invalid mapped directory size or missing first data block");
        first = d->blocks[0].data;
        if (xfs_be32(first) == DIR_BLOCK) {
                unsigned count = xfs_be32(first + XFS_BLOCK_SIZE - 8);
                unsigned end;

                if (size != XFS_BLOCK_SIZE || d->nblocks != 1 ||
                    count > (XFS_BLOCK_SIZE - DIR_HEADER - 8) / 8)
                        bad_dir(d, "invalid block-form index size");
                end = XFS_BLOCK_SIZE - 8 - count * 8;
                data_entries(d, first, 0, end);
                check_leaf(d, first + end, count, xfs_be32(first + XFS_BLOCK_SIZE - 4));
        } else {
                size_t i;

                for (i = 0; i < d->nblocks && d->blocks[i].logical < INDEX_LBN; i++) {
                        struct native_dir_block *b = &d->blocks[i];

                        if (b->logical >= size / XFS_BLOCK_SIZE || xfs_be32(b->data) != DIR_DATA)
                                bad_dir(d, "invalid data block mapping");
                        data_entries(d, b->data, b->logical, XFS_BLOCK_SIZE);
                }
                if (i == d->nblocks || d->blocks[i].logical != INDEX_LBN)
                        bad_dir(d, "missing index root");
                const unsigned char *index = d->blocks[i].data;
                unsigned level = xfs_be16(index + 8) == DIR_NODE ? xfs_be16(index + 14) : 0;

                if (level >= DIR_DEPTH || (level == 0 && xfs_be16(index + 8) == DIR_NODE))
                        bad_dir(d, "invalid index depth");
                check_index(d, (uint32_t)INDEX_LBN, level, 1);
                for (unsigned l = 0; l <= level; l++)
                        if (d->next[l] != 0)
                                bad_dir(d, "unterminated index sibling chain");
                for (; i < d->nblocks; i++) {
                        struct native_dir_block *b = &d->blocks[i];

                        if (b->logical < 2 * INDEX_LBN) {
                                if (!b->indexed)
                                        bad_dir(d, "disconnected index block");
                        } else if (b->logical >= 3 * INDEX_LBN || xfs_be32(b->data) != DIR_FREE) {
                                bad_dir(d, "invalid free-index block");
                        }
                }
        }
        for (size_t i = 0; i < d->count; i++)
                if (!d->entries[i].indexed)
                        bad_dir(d, "live entry is missing from the index");
}

static int
by_name(const void *a, const void *b)
{
        const struct dir_entry *left = a, *right = b;

        if (left->length != right->length)
                return left->length < right->length ? -1 : 1;
        return memcmp(left->name, right->name, left->length);
}

void
xfs_check_directory(struct native_catalog *cat, struct native_file *file,
    struct native_dir_block *blocks, size_t nblocks)
{
        struct directory d = { .catalog = cat, .file = file, .blocks = blocks, .nblocks = nblocks };
        uint64_t size = xfs_be64(file->inode + 56);

        if (file->inode[5] == XFS_FORK_LOCAL)
                short_directory(&d, file->inode + XFS_INODE_CORE, (size_t)size);
        else
                mapped_directory(&d, size);
        if (d.dot != 1 || d.dotdot != 1)
                bad_dir(&d, "missing dot or dot-dot entry");
        qsort(d.entries, d.count, sizeof(*d.entries), by_name);
        for (size_t i = 1; i < d.count; i++)
                if (by_name(&d.entries[i - 1], &d.entries[i]) == 0)
                        bad_dir(&d, "duplicate directory name");
        free(d.entries);
}

void
xfs_check_connectivity(struct native_catalog *cat)
{
        struct native_file *root = find_file(cat, cat->root);

        if (root == NULL || native_type(root) != NATIVE_DIR_TYPE ||
            root->parent != root->ino || root->named_by != 0)
                errx(1, "invalid root directory or root parent");
        for (unsigned i = 0; i < sizeof(cat->internal) / sizeof(cat->internal[0]); i++) {
                uint64_t ino = cat->internal[i];

                if (ino != 0 && ino != UINT64_MAX && find_file(cat, ino) == NULL)
                        errx(1, "internal inode %" PRIu64 " is not allocated", ino);
        }
        root->visited = 2;
        for (size_t i = 0; i < cat->count; i++) {
                struct native_file *file = &cat->files[i];

                if (is_internal(cat, file->ino)) {
                        if (file->links != 0 || native_type(file) != 0100000)
                                errx(1, "invalid internal inode %" PRIu64, file->ino);
                        continue;
                }
                if (file->links == 0 || file->links != xfs_be32(file->inode + 16))
                        errx(1, "directory references disagree with link count of inode %" PRIu64,
                            file->ino);
                if (native_type(file) == NATIVE_DIR_TYPE && file != root &&
                    (file->named_by == 0 || file->named_by != file->parent))
                        errx(1, "directory inode %" PRIu64 " is disconnected or has a wrong parent",
                            file->ino);
        }
        for (size_t i = 0; i < cat->count; i++) {
                struct native_file *file = &cat->files[i], *walk = file;

                if (native_type(file) != NATIVE_DIR_TYPE)
                        continue;
                while (walk->visited == 0) {
                        walk->visited = 1;
                        walk = find_file(cat, walk->parent);
                }
                if (walk->visited == 1)
                        errx(1, "directory ancestry cycle at inode %" PRIu64, walk->ino);
                for (walk = file; walk->visited == 1; walk = find_file(cat, walk->parent))
                        walk->visited = 2;
        }
}
