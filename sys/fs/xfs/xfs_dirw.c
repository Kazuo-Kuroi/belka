/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-07
 * SPDX-License-Identifier: MIT
 */

/*
 * Changes to version 2 directory blocks. A block-form directory has one
 * block that holds the data entries from the front and the hash index at
 * the back, ending with the index's entry and stale counts. A leaf-form
 * directory has data blocks of entries alone and one leaf block: the
 * hash index from the front and, at the back, the longest unused region
 * of each data block and their count. These are functions of the
 * blocks' bytes alone; the writer reads, logs and writes them.
 *
 * Every data entry and unused region ends with a tag that gives its own
 * offset. Entries keep their offsets for as long as they live, since
 * readdir cookies and index addresses name them. The header's three
 * best-free slots list the longest unused regions, longest first.
 * See doc/design/xfs-v4.md.
 */
#include <sys/errno.h>
#include <sys/systm.h>

#include "fs/xfs/xfs.h"

#define BLOCK_MAGIC     0x58443242
#define DATA_MAGIC      0x58443244
#define LEAF_MAGIC      0xd2f1
#define LEAFN_MAGIC     0xd2ff
#define LEAF_HEADER     16
#define HEADER          16
#define FREE_TAG        0xffff
#define TAIL            8
#define FT_DIR          2

static void
put16(unsigned char *p, unsigned v)
{
        p[0] = (unsigned char)(v >> 8);
        p[1] = (unsigned char)v;
}

static void
put32(unsigned char *p, uint32_t v)
{
        put16(p, v >> 16);
        put16(p + 2, v & 0xffff);
}

static void
put64(unsigned char *p, uint64_t v)
{
        put32(p, (uint32_t)(v >> 32));
        put32(p + 4, (uint32_t)v);
}

static unsigned
entry_size(unsigned len, unsigned ftype)
{
        return (11 + len + ftype + 7) & ~7u;
}

/* The block's geometry, once checked. */
struct block {
        unsigned size, ftype;
        unsigned end;           /* where the index starts */
        unsigned count, stale;
};

static void
make_free(unsigned char *p, unsigned at, unsigned bytes)
{
        put16(p + at, FREE_TAG);
        put16(p + at + 2, bytes);
        put16(p + at + bytes - 2, at);
}

/* Bytes of the data object at at, which the walk has checked. */
static unsigned
object_size(const unsigned char *p, unsigned at, unsigned ftype)
{
        if (xfs_be16(p + at) == FREE_TAG)
                return xfs_be16(p + at + 2);
        return entry_size(p[at + 8], ftype);
}

/*
 * Check the block: its magic and counts, and that the data objects tile
 * the space before the index exactly, each tagged with its offset.
 */
static int
block_open(const unsigned char *p, unsigned size, unsigned ftype, struct block *b)
{
        unsigned stale = 0;

        b->size = size;
        b->ftype = ftype;
        if (xfs_be32(p) == DATA_MAGIC) {
                /* A data block of a leaf directory: entries alone. */
                b->count = b->stale = 0;
                b->end = size;
        } else {
                b->count = xfs_be32(p + size - TAIL);
                b->stale = xfs_be32(p + size - 4);
                if (xfs_be32(p) != BLOCK_MAGIC ||
                    b->count > (size - TAIL - HEADER) / 8 || b->stale > b->count)
                        return EIO;
                b->end = size - TAIL - b->count * 8;
        }
        for (unsigned at = HEADER; at < b->end;) {
                unsigned bytes;

                if (b->end - at < 8)
                        return EIO;
                if (xfs_be16(p + at) == FREE_TAG) {
                        bytes = xfs_be16(p + at + 2);
                        if (bytes < 8 || (bytes & 7) != 0)
                                return EIO;
                } else {
                        if (p[at + 8] == 0)
                                return EIO;
                        bytes = entry_size(p[at + 8], ftype);
                }
                if (bytes > b->end - at || xfs_be16(p + at + bytes - 2) != at)
                        return EIO;
                at += bytes;
        }
        for (unsigned i = 0; i < b->count; i++)
                if (xfs_be32(p + b->end + 8 * i + 4) == 0)
                        stale++;
        return stale == b->stale ? 0 : EIO;
}

/* Rewrite the best-free slots from the unused regions. */
static void
set_bestfree(unsigned char *p, const struct block *b)
{
        unsigned off[3] = { 0, 0, 0 }, len[3] = { 0, 0, 0 };

        for (unsigned at = HEADER; at < b->end;) {
                unsigned bytes = object_size(p, at, b->ftype);

                if (xfs_be16(p + at) == FREE_TAG) {
                        for (unsigned i = 0; i < 3; i++) {
                                if (bytes <= len[i])
                                        continue;
                                for (unsigned j = 2; j > i; j--) {
                                        off[j] = off[j - 1];
                                        len[j] = len[j - 1];
                                }
                                off[i] = at;
                                len[i] = bytes;
                                break;
                        }
                }
                at += bytes;
        }
        for (unsigned i = 0; i < 3; i++) {
                put16(p + 4 + 4 * i, off[i]);
                put16(p + 6 + 4 * i, len[i]);
        }
}

/* The unused region that ends where the index starts, or 0. */
static unsigned
trailing_free(const unsigned char *p, const struct block *b)
{
        unsigned at;

        if (b->end <= HEADER)
                return 0;
        at = xfs_be16(p + b->end - 2);
        if (at < HEADER || at >= b->end || xfs_be16(p + at) != FREE_TAG ||
            xfs_be16(p + at + 2) != b->end - at)
                return 0;
        return at;
}

/* Drop the stale index entries; the space they held joins the data. */
static void
compact_index(unsigned char *p, struct block *b)
{
        const unsigned live = b->count - b->stale;
        const unsigned end = b->size - TAIL - live * 8;
        unsigned at, j = live;

        if (b->stale == 0)
                return;
        for (unsigned i = b->count; i-- > 0;) {
                const unsigned char *e = p + b->end + 8 * i;

                if (xfs_be32(e + 4) != 0)
                        memmove(p + end + 8 * --j, e, 8);
        }
        at = trailing_free(p, b);
        if (at == 0)
                at = b->end;
        memset(p + b->end, 0, end - b->end);
        make_free(p, at, end - at);
        b->end = end;
        b->count = live;
        b->stale = 0;
        put32(p + b->size - TAIL, live);
        put32(p + b->size - 4, 0);
}

/* The entry of bytes bytes at at joins the unused regions next to it. */
static void
free_entry(unsigned char *p, const struct block *b, unsigned at, unsigned bytes)
{
        unsigned start = at;
        const unsigned next = at + bytes;

        if (at > HEADER) {
                const unsigned prev = xfs_be16(p + at - 2);

                if (xfs_be16(p + prev) == FREE_TAG) {
                        start = prev;
                        bytes += at - prev;
                }
        }
        if (next < b->end && xfs_be16(p + next) == FREE_TAG)
                bytes += xfs_be16(p + next + 2);
        memset(p + start, 0, bytes);
        make_free(p, start, bytes);
        set_bestfree(p, b);
}

/* Write an entry at at and give it the index entry at slot. */
static void
put_entry(unsigned char *p, unsigned at, unsigned ftype, const char *name, unsigned len,
    uint64_t ino, unsigned type)
{
        const unsigned bytes = entry_size(len, ftype);

        memset(p + at, 0, bytes);
        put64(p + at, ino);
        p[at + 8] = (unsigned char)len;
        memcpy(p + at + 9, name, len);
        if (ftype)
                p[at + 9 + len] = (unsigned char)type;
        put16(p + at + bytes - 2, at);
}

/* Insert an index entry for hash and offset at, in hash order. */
static void
put_index(unsigned char *p, struct block *b, uint32_t hash, unsigned at)
{
        unsigned i = 0;

        while (i < b->count && xfs_be32(p + b->end + 8 * i) <= hash)
                i++;
        memmove(p + b->end - 8, p + b->end, 8 * i);
        b->end -= 8;
        b->count++;
        put32(p + b->end + 8 * i, hash);
        put32(p + b->end + 8 * i + 4, at / 8);
        put32(p + b->size - TAIL, b->count);
}

int
xfs_dir_block_find(const unsigned char *p, unsigned size, unsigned ftype, const char *name,
    unsigned len, unsigned *at, uint64_t *ino)
{
        struct block b;
        int error = block_open(p, size, ftype, &b);

        if (error != 0)
                return error;
        for (unsigned i = HEADER; i < b.end; i += object_size(p, i, ftype)) {
                if (xfs_be16(p + i) != FREE_TAG && p[i + 8] == len &&
                    memcmp(p + i + 9, name, len) == 0) {
                        *at = i;
                        *ino = xfs_be64(p + i);
                        return 0;
                }
        }
        return ENOENT;
}

/*
 * Add an entry, which the caller has checked is not there, in the first
 * unused region that holds it, after taking eight bytes for its index
 * entry from the region before the index. ENOSPC when the block has no
 * room; the directory then needs the leaf form.
 */
int
xfs_dir_block_add(unsigned char *p, unsigned size, unsigned ftype, const char *name,
    unsigned len, uint64_t ino, unsigned type, unsigned *offset)
{
        const unsigned need = entry_size(len, ftype);
        struct block b;
        unsigned tail, room, at;
        int error = block_open(p, size, ftype, &b);

        if (error != 0)
                return error;
        if (len == 0 || len > 255)
                return EINVAL;
        compact_index(p, &b);
        tail = trailing_free(p, &b);
        if (tail == 0)
                return ENOSPC;
        for (at = HEADER; at < b.end; at += object_size(p, at, ftype)) {
                if (xfs_be16(p + at) != FREE_TAG)
                        continue;
                room = xfs_be16(p + at + 2) - (at == tail ? 8 : 0);
                if (room >= need)
                        break;
        }
        if (at >= b.end)
                return ENOSPC;

        /* The index grows down over the end of the last region. */
        room = b.end - 8 - tail;
        if (room != 0)
                make_free(p, tail, room);
        put_index(p, &b, xfs_da_hash((const unsigned char *)name, len), at);
        room = xfs_be16(p + at + 2);
        if (at == tail)
                room = b.end - tail;
        put_entry(p, at, ftype, name, len, ino, type);
        if (room > need)
                make_free(p, at + need, room - need);
        set_bestfree(p, &b);
        *offset = at;
        return 0;
}

/*
 * Remove name's entry, returning its inode number: its index entry goes
 * stale and its bytes join the unused regions next to it.
 */
int
xfs_dir_block_remove(unsigned char *p, unsigned size, unsigned ftype, const char *name,
    unsigned len, uint64_t *ino)
{
        struct block b;
        unsigned at, i;
        int error = xfs_dir_block_find(p, size, ftype, name, len, &at, ino);

        if (error != 0)
                return error;
        (void)block_open(p, size, ftype, &b);
        for (i = 0; i < b.count; i++)
                if (xfs_be32(p + b.end + 8 * i + 4) == at / 8)
                        break;
        if (i == b.count || xfs_be32(p + b.end + 8 * i) !=
            xfs_da_hash((const unsigned char *)name, len))
                return EIO;
        put32(p + b.end + 8 * i + 4, 0);
        put32(p + size - 4, ++b.stale);
        free_entry(p, &b, at, entry_size(len, ftype));
        return 0;
}

/*
 * Make directory self's block from its short-form data: "." and "..",
 * then each entry at the offset it had, with unused regions in the gaps
 * and up to the index. EIO if the data is bad or does not fit.
 */
int
xfs_dir_block_from_short(const unsigned char *sf, unsigned sfsize, unsigned ftype,
    uint64_t self, unsigned char *p, unsigned size)
{
        const unsigned width = sf[1] != 0 ? 8 : 4, count = sf[0] + 2u;
        struct block b = { size, ftype, size - TAIL - count * 8, 0, 0 };
        unsigned cursor = 2 + width, next;
        uint64_t parent;

        if (sfsize < 2 + width || count * 8 > size - TAIL - HEADER)
                return EIO;
        parent = width == 8 ? xfs_be64(sf + 2) : xfs_be32(sf + 2);
        memset(p, 0, size);
        put32(p, BLOCK_MAGIC);
        put_entry(p, HEADER, ftype, ".", 1, self, FT_DIR);
        next = HEADER + entry_size(1, ftype);
        put_entry(p, next, ftype, "..", 2, parent, FT_DIR);
        next += entry_size(2, ftype);
        if (next > b.end)
                return EIO;
        /* The index fills from the end; "." and ".." sort by hash below. */
        put32(p + b.end, '.');
        put32(p + b.end + 4, HEADER / 8);
        put32(p + b.end + 8, ('.' << 7) ^ '.');
        put32(p + b.end + 12, (HEADER + entry_size(1, ftype)) / 8);
        for (unsigned i = 0; i < sf[0]; i++) {
                const unsigned char *e = sf + cursor;
                unsigned len, off, bytes;
                uint64_t ino;

                if (sfsize - cursor < 3 || e[0] == 0 ||
                    sfsize - cursor < 3 + e[0] + ftype + width)
                        return EIO;
                len = e[0];
                off = xfs_be16(e + 1);
                bytes = entry_size(len, ftype);
                if (off < next || (off & 7) != 0 || off + bytes > b.end)
                        return EIO;
                if (off > next)
                        make_free(p, next, off - next);
                ino = width == 8 ? xfs_be64(e + 3 + len + ftype) :
                    xfs_be32(e + 3 + len + ftype);
                put_entry(p, off, ftype, (const char *)e + 3, len, ino,
                    ftype ? e[3 + len] : 0);
                put32(p + b.end + 8 * (i + 2), xfs_da_hash(e + 3, len));
                put32(p + b.end + 8 * (i + 2) + 4, off / 8);
                next = off + bytes;
                cursor += 3 + len + ftype + width;
        }
        if (cursor != sfsize)
                return EIO;
        if (next < b.end)
                make_free(p, next, b.end - next);

        /* Order the index by hash: an insertion sort of at most 257. */
        for (unsigned i = 1; i < count; i++) {
                unsigned char e[8];
                unsigned j = i;

                memcpy(e, p + b.end + 8 * i, 8);
                while (j > 0 && xfs_be32(p + b.end + 8 * (j - 1)) > xfs_be32(e)) {
                        memcpy(p + b.end + 8 * j, p + b.end + 8 * (j - 1), 8);
                        j--;
                }
                memcpy(p + b.end + 8 * j, e, 8);
        }
        b.count = count;
        put32(p + size - TAIL, count);
        put32(p + size - 4, 0);
        set_bestfree(p, &b);
        return block_open(p, size, ftype, &b);
}

/* An empty data block: the header, then one unused region to the end. */
void
xfs_dir_data_init(unsigned char *p, unsigned size)
{
        const struct block b = { size, 0, size, 0, 0 };

        memset(p, 0, size);
        put32(p, DATA_MAGIC);
        make_free(p, HEADER, size - HEADER);
        set_bestfree(p, &b);
}

/* The length of a block's or data block's longest unused region. */
unsigned
xfs_dir_data_best(const unsigned char *p)
{
        return xfs_be16(p + 6);
}

/*
 * Add an entry to a data block in the first unused region that holds it,
 * returning its offset in the block. ENOSPC when none does.
 */
int
xfs_dir_data_add(unsigned char *p, unsigned size, unsigned ftype, const char *name,
    unsigned len, uint64_t ino, unsigned type, unsigned *offset)
{
        const unsigned need = entry_size(len, ftype);
        struct block b;
        unsigned at, room = 0;
        int error = block_open(p, size, ftype, &b);

        if (error != 0)
                return error;
        if (xfs_be32(p) != DATA_MAGIC || len == 0 || len > 255)
                return EINVAL;
        for (at = HEADER; at < b.end; at += object_size(p, at, ftype)) {
                if (xfs_be16(p + at) != FREE_TAG)
                        continue;
                room = xfs_be16(p + at + 2);
                if (room >= need)
                        break;
        }
        if (at >= b.end)
                return ENOSPC;
        put_entry(p, at, ftype, name, len, ino, type);
        if (room > need)
                make_free(p, at + need, room - need);
        set_bestfree(p, &b);
        *offset = at;
        return 0;
}

/* Remove the entry at offset at of a data block, if one starts there. */
int
xfs_dir_data_remove(unsigned char *p, unsigned size, unsigned ftype, unsigned at)
{
        struct block b;
        unsigned i;
        int error = block_open(p, size, ftype, &b);

        if (error != 0)
                return error;
        if (xfs_be32(p) != DATA_MAGIC)
                return EINVAL;
        for (i = HEADER; i < at && i < b.end; i += object_size(p, i, ftype))
                ;
        if (i != at || at >= b.end || xfs_be16(p + at) == FREE_TAG)
                return EIO;
        free_entry(p, &b, at, entry_size(p[at + 8], ftype));
        return 0;
}

/*
 * Check a single leaf block: its magic, its counts, and room for its
 * entries before the best-free table.
 */
static int
leaf_open(const unsigned char *leaf, unsigned size, unsigned *count, unsigned *stale,
    unsigned *tail)
{
        const unsigned magic = xfs_be16(leaf + 8);
        unsigned dead = 0, nbests = 0;
        uint32_t prev = 0;

        *count = xfs_be16(leaf + 12);
        *stale = xfs_be16(leaf + 14);
        if (magic == LEAF_MAGIC) {
                nbests = xfs_be32(leaf + size - 4);
                if (nbests > (size - LEAF_HEADER - 4) / 2)
                        return EIO;
        } else if (magic != LEAFN_MAGIC) {
                return EIO;
        }
        *tail = magic == LEAF_MAGIC ? 4 + 2 * nbests : 0;
        if (LEAF_HEADER + *count * 8 > size - *tail || *stale > *count)
                return EIO;
        for (unsigned i = 0; i < *count; i++) {
                const unsigned char *entry = leaf + LEAF_HEADER + 8 * i;
                uint32_t hash = xfs_be32(entry);

                if (hash < prev)
                        return EIO;
                prev = hash;
                if (xfs_be32(entry + 4) == 0)
                        dead++;
        }
        return dead == *stale ? 0 : EIO;
}

/* Drop the leaf's stale entries. */
static void
leaf_compact(unsigned char *leaf, unsigned *count, unsigned *stale)
{
        unsigned j = 0;

        for (unsigned i = 0; i < *count; i++) {
                const unsigned char *e = leaf + LEAF_HEADER + 8 * i;

                if (xfs_be32(e + 4) != 0)
                        memmove(leaf + LEAF_HEADER + 8 * j++, e, 8);
        }
        memset(leaf + LEAF_HEADER + 8 * j, 0, 8 * (*count - j));
        *count = j;
        *stale = 0;
        put16(leaf + 12, j);
        put16(leaf + 14, 0);
}

/*
 * Turn block p into a leaf directory's first data block and make its
 * leaf: the live index entries in order, and one best-free entry.
 */
int
xfs_dir_block_to_leaf(unsigned char *p, unsigned size, unsigned ftype, unsigned char *leaf)
{
        struct block b;
        unsigned n = 0, at;
        int error = block_open(p, size, ftype, &b);

        if (error != 0)
                return error;
        if (xfs_be32(p) != BLOCK_MAGIC)
                return EINVAL;
        memset(leaf, 0, size);
        put16(leaf + 8, LEAF_MAGIC);
        for (unsigned i = 0; i < b.count; i++) {
                const unsigned char *e = p + b.end + 8 * i;

                if (xfs_be32(e + 4) != 0)
                        memcpy(leaf + LEAF_HEADER + 8 * n++, e, 8);
        }
        put16(leaf + 12, n);
        /* The index and the counts become unused space. */
        at = trailing_free(p, &b);
        if (at == 0)
                at = b.end;
        memset(p + at, 0, size - at);
        make_free(p, at, size - at);
        put32(p, DATA_MAGIC);
        b.end = size;
        b.count = b.stale = 0;
        set_bestfree(p, &b);
        put16(leaf + size - 6, xfs_dir_data_best(p));
        put32(leaf + size - 4, 1);
        return 0;
}

/* Whether the leaf, with extra more best-free entries, holds one more entry. */
int
xfs_dir_leaf_room(const unsigned char *leaf, unsigned size, unsigned extra)
{
        unsigned count, stale, tail;
        int error = leaf_open(leaf, size, &count, &stale, &tail);

        if (error != 0)
                return error;
        return LEAF_HEADER + (count - stale + 1) * 8 <= size - tail - 2 * extra ?
            0 : ENOSPC;
}

/* The leaf's entry count, or -1 if the leaf is bad. */
int
xfs_dir_leaf_count(const unsigned char *leaf, unsigned size)
{
        unsigned count, stale, tail;

        return leaf_open(leaf, size, &count, &stale, &tail) == 0 ? (int)count : -1;
}

/* Data block db's best-free length, from the leaf's table. */
unsigned
xfs_dir_leaf_best(const unsigned char *leaf, unsigned size, unsigned db)
{
        const unsigned nbests = xfs_be32(leaf + size - 4);

        return xfs_be16(leaf + size - 4 - 2 * (nbests - db));
}

void
xfs_dir_leaf_set_best(unsigned char *leaf, unsigned size, unsigned db, unsigned best)
{
        const unsigned nbests = xfs_be32(leaf + size - 4);

        put16(leaf + size - 4 - 2 * (nbests - db), best);
}

/* Index a new entry at data address address, after any of the same hash. */
int
xfs_dir_leaf_add(unsigned char *leaf, unsigned size, uint32_t hash, uint32_t address)
{
        unsigned count, stale, tail, i = 0;
        int error = leaf_open(leaf, size, &count, &stale, &tail);

        if (error != 0)
                return error;
        if (LEAF_HEADER + (count + 1) * 8 > size - tail)
                leaf_compact(leaf, &count, &stale);
        if (LEAF_HEADER + (count + 1) * 8 > size - tail)
                return ENOSPC;
        while (i < count && xfs_be32(leaf + LEAF_HEADER + 8 * i) <= hash)
                i++;
        memmove(leaf + LEAF_HEADER + 8 * (i + 1), leaf + LEAF_HEADER + 8 * i, 8 * (count - i));
        put32(leaf + LEAF_HEADER + 8 * i, hash);
        put32(leaf + LEAF_HEADER + 8 * i + 4, address);
        put16(leaf + 12, count + 1);
        return 0;
}

/* The index entry for hash and address goes stale. */
int
xfs_dir_leaf_remove(unsigned char *leaf, unsigned size, uint32_t hash, uint32_t address)
{
        unsigned count, stale, tail;
        int error = leaf_open(leaf, size, &count, &stale, &tail);

        if (error != 0)
                return error;
        for (unsigned i = 0; i < count; i++) {
                unsigned char *e = leaf + LEAF_HEADER + 8 * i;

                if (xfs_be32(e) == hash && xfs_be32(e + 4) == address) {
                        put32(e + 4, 0);
                        put16(leaf + 14, stale + 1);
                        return 0;
                }
        }
        return EIO;
}

/* Data address i of the leaf's index, with its hash, or 0 past the end. */
uint32_t
xfs_dir_leaf_entry(const unsigned char *leaf, unsigned i, uint32_t *hash)
{
        if (i >= xfs_be16(leaf + 12))
                return 0;
        *hash = xfs_be32(leaf + LEAF_HEADER + 8 * i);
        return xfs_be32(leaf + LEAF_HEADER + 8 * i + 4);
}

/* Append a best-free entry for a new data block. */
int
xfs_dir_leaf_add_best(unsigned char *leaf, unsigned size, unsigned best)
{
        unsigned count, stale, tail;
        int error = leaf_open(leaf, size, &count, &stale, &tail);

        if (error != 0)
                return error;
        if (tail == 0)
                return EINVAL;
        const unsigned nbests = (tail - 4) / 2;

        if (LEAF_HEADER + count * 8 > size - tail - 2)
                leaf_compact(leaf, &count, &stale);
        if (LEAF_HEADER + count * 8 > size - tail - 2)
                return ENOSPC;
        memmove(leaf + size - 4 - 2 * (nbests + 1), leaf + size - 4 - 2 * nbests, 2 * nbests);
        put16(leaf + size - 6, best);
        put32(leaf + size - 4, nbests + 1);
        return 0;
}
