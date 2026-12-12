/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/*
 * Version 2 directories. Lookups follow the hash index of block, leaf and
 * node directories; readdir walks the data entries in offset order.
 */
#include <sys/buf.h>
#include <sys/dirent.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/systm.h>
#include <sys/uio.h>

#include "fs/xfs/xfs.h"

#define DIR2_BLOCK      0x58443242
#define DIR2_DATA       0x58443244
#define DIR2_HEADER     16
#define DIR2_FREE       0xffff
#define DIR2_LEAF1      0xd2f1
#define DIR2_LEAFN      0xd2ff
#define DA_NODE         0xfebe
#define DA_HEADER       16
#define DA_MAXDEPTH     5

struct dir_walk {
        const char *name;
        size_t namelen;
        uint64_t ino;
        struct uio *uio;
        int stopped;
};

static int
emit(struct dir_walk *walk, uint64_t at, uint64_t next, uint64_t ino,
    const unsigned char *name, unsigned len)
{
        if (ino == 0 || len == 0)
                return EIO;
        for (unsigned i = 0; i < len; i++)
                if (name[i] == 0 || name[i] == '/')
                        return EIO;
        if (walk->name != NULL) {
                if (walk->namelen == len && memcmp(walk->name, name, len) == 0) {
                        walk->ino = ino;
                        walk->stopped = 1;
                }
        } else if (at >= (uint64_t)walk->uio->uio_offset) {
                union {
                        uint64_t align;
                        unsigned char bytes[DIRENT_RECLEN(255)];
                } record = { 0 };
                struct dirent *de = (struct dirent *)record.bytes;
                int error;

                de->d_ino = ino;
                de->d_off = (off_t)next;
                de->d_reclen = DIRENT_RECLEN(len);
                if (walk->uio->uio_resid < de->d_reclen) {
                        walk->stopped = 1;
                        return 0;
                }
                memcpy(de->d_name, name, len);
                error = uiomove(record.bytes, de->d_reclen, UIO_READ, walk->uio);
                if (error != 0)
                        return error;
                walk->uio->uio_offset = (off_t)next;
        }
        return 0;
}

static int
short_dir_header(const unsigned char *p, size_t size, unsigned *width, uint64_t *parent)
{
        if (size < 6)
                return EIO;
        *width = p[1] ? 8 : 4;
        if (size < 2 + *width || p[1] > p[0] + 1u)
                return EIO;
        *parent = *width == 8 ? xfs_be64(p + 2) : xfs_be32(p + 2);
        return 0;
}

int
xfs_empty_short_dir(const unsigned char *p, size_t size, uint64_t *parent)
{
        unsigned width;
        int error = short_dir_header(p, size, &width, parent);

        if (error != 0)
                return error;
        return p[0] == 0 && size == 2 + width && p[1] == (*parent > UINT32_MAX) ? 0 : EIO;
}

static int
short_dir(struct xfs_inode *ip, struct dir_walk *walk)
{
        const unsigned char *p = ip->fork;
        size_t size = (size_t)ip->attr.va_size;
        unsigned wide, count, cursor, width, last = 0, high;
        uint64_t self = ip->attr.va_nodeid, parent;
        int error = short_dir_header(p, size, &width, &parent);

        if (error != 0)
                return error;
        count = p[0];
        wide = p[1];
        cursor = 2 + width;
        high = parent > UINT32_MAX;
        error = emit(walk, 0, 1, self, (const unsigned char *)".", 1);
        if (error != 0 || walk->stopped)
                return error;
        error = emit(walk, 1, 2, parent, (const unsigned char *)"..", 2);
        if (error != 0 || walk->stopped)
                return error;

        for (unsigned i = 0; i < count; i++) {
                const unsigned char *entry = p + cursor;
                unsigned len, off, bytes;
                uint64_t ino;

                if (size - cursor < 3)
                        return EIO;
                len = entry[0];
                off = xfs_be16(entry + 1);
                bytes = 3 + len + ip->mount->ftype + width;
                if (bytes > size - cursor || off < 48 || (off & 7) != 0 ||
                    off < last)
                        return EIO;
                last = off + ((11 + len + ip->mount->ftype + 7) & ~7u);
                if (last > ((unsigned)XFS_BLOCK_SIZE << ip->mount->dir_shift))
                        return EIO;
                ino = wide ? xfs_be64(entry + bytes - width) :
                    xfs_be32(entry + bytes - width);
                high += ino > UINT32_MAX;
                error = emit(walk, i + 2, i + 3, ino, entry + 3, len);
                if (error != 0 || walk->stopped)
                        return error;
                cursor += bytes;
        }
        return cursor == size && high == wide ? 0 : EIO;
}

static int
block_dir_index(const unsigned char *p, unsigned size, unsigned *end, unsigned *live)
{
        unsigned count = xfs_be32(p + size - 8);
        unsigned stale = xfs_be32(p + size - 4);

        if (count > (size - 8 - DIR2_HEADER) / 8 || stale > count)
                return EIO;
        *end = size - 8 - count * 8;
        *live = count - stale;
        return 0;
}

/* A zero name length denotes a free record. */
static int
dir_record(const unsigned char *p, unsigned at, unsigned end, unsigned ftype,
    unsigned *bytes, unsigned *len)
{
        if (end - at < 8)
                return EIO;
        if (xfs_be16(p + at) == DIR2_FREE) {
                *bytes = xfs_be16(p + at + 2);
                *len = 0;
                if (*bytes < 8 || (*bytes & 7) != 0)
                        return EIO;
        } else {
                if (end - at < 16 || p[at + 8] == 0)
                        return EIO;
                *len = p[at + 8];
                *bytes = (11 + *len + ftype + 7) & ~7u;
        }
        return *bytes <= end - at && xfs_be16(p + at + *bytes - 2) == at ? 0 : EIO;
}

int
xfs_empty_block_dir(const unsigned char *p, unsigned size, unsigned ftype,
    uint64_t self, uint64_t *parent)
{
        unsigned end, live, dot = 0, dotdot = 0;
        const unsigned tail = size - 8;

        if (xfs_be32(p) != DIR2_BLOCK || block_dir_index(p, size, &end, &live) != 0 ||
            live != 2)
                return EIO;
        for (unsigned at = DIR2_HEADER; at < end;) {
                unsigned bytes, len;
                int error = dir_record(p, at, end, ftype, &bytes, &len);

                if (error != 0)
                        return error;
                if (len != 0) {
                        if (p[at + 9] != '.')
                                return EIO;
                        if (len == 1 && dot == 0 && xfs_be64(p + at) == self) {
                                dot = at / 8;
                        } else if (len == 2 && dotdot == 0 && p[at + 10] == '.') {
                                dotdot = at / 8;
                                *parent = xfs_be64(p + at);
                        } else {
                                return EIO;
                        }
                }
                at += bytes;
        }
        if (dot == 0 || dotdot == 0)
                return EIO;
        for (unsigned at = end; at < tail; at += 8) {
                uint32_t address = xfs_be32(p + at + 4);
                uint32_t hash = xfs_be32(p + at);

                if (address == 0)
                        continue;
                if (address == dot && hash == '.')
                        dot = 0;
                else if (address == dotdot && hash == (('.' << 7) ^ '.'))
                        dotdot = 0;
                else
                        return EIO;
        }
        return dot == 0 && dotdot == 0 ? 0 : EIO;
}

#define DIR2_FREE_MAGIC 0x58443246

/*
 * One directory block of a leaf or node directory, at its logical byte
 * offset, for a directory that must be empty. Data blocks may name only
 * "." (the directory itself) and "..", once each. Leaf blocks may index
 * only those two records, and their stale count must match their unused
 * entries. Node and free-index blocks are checked by magic. Blocks are
 * passed in logical order, so data blocks precede the index.
 */
int
xfs_empty_dir_block(const unsigned char *p, unsigned size, uint64_t offset,
    unsigned ftype, struct xfs_empty_dir *dir)
{
        if (offset < XFS_DIR_SPACE) {
                if (xfs_be32(p) != DIR2_DATA)
                        return EIO;
                for (unsigned at = DIR2_HEADER; at < size;) {
                        unsigned bytes, len;
                        int error = dir_record(p, at, size, ftype, &bytes, &len);

                        if (error != 0)
                                return error;
                        if (len == 1 && p[at + 9] == '.' && dir->dot == 0 &&
                            xfs_be64(p + at) == dir->self) {
                                dir->dot = (uint32_t)((offset + at) / 8);
                        } else if (len == 2 && p[at + 9] == '.' && p[at + 10] == '.' &&
                            dir->dotdot == 0) {
                                dir->dotdot = (uint32_t)((offset + at) / 8);
                                dir->parent = xfs_be64(p + at);
                        } else if (len != 0) {
                                return EIO;
                        }
                        at += bytes;
                }
                dir->data_end = offset + size;
                return 0;
        }
        if (offset >= 2 * XFS_DIR_SPACE)
                return offset < 3 * XFS_DIR_SPACE &&
                    xfs_be32(p) == DIR2_FREE_MAGIC ? 0 : EIO;

        unsigned magic = xfs_be16(p + 8), count = xfs_be16(p + 12);

        if (magic == DA_NODE)
                return xfs_be16(p + 14) != 0 && count != 0 &&
                    count <= (size - DA_HEADER) / 8 ? 0 : EIO;
        if ((magic != DIR2_LEAF1 && magic != DIR2_LEAFN) ||
            count > (size - DA_HEADER) / 8)
                return EIO;
        unsigned stale = xfs_be16(p + 14), unused = 0;

        for (unsigned i = 0; i < count; i++) {
                const unsigned char *e = p + DA_HEADER + i * 8;
                uint32_t hash = xfs_be32(e), address = xfs_be32(e + 4);

                if (address == 0)
                        unused++;
                else if (address == dir->dot && hash == '.' && !(dir->indexed & 1))
                        dir->indexed |= 1;
                else if (address == dir->dotdot && hash == (('.' << 7) ^ '.') &&
                    !(dir->indexed & 2))
                        dir->indexed |= 2;
                else
                        return EIO;
        }
        dir->leaves++;
        return unused == stale ? 0 : EIO;
}

/* After the last block: both records exist and the index names both. */
int
xfs_empty_dir_done(const struct xfs_empty_dir *dir)
{
        return dir->dot != 0 && dir->dotdot != 0 && dir->indexed == 3 &&
            dir->leaves != 0 ? 0 : EIO;
}

static int
dir_block(struct xfs_inode *ip, struct dir_walk *walk, unsigned char *p,
    uint64_t offset, unsigned size)
{
        unsigned end = size;
        uint32_t magic = xfs_be32(p);

        if (magic == DIR2_BLOCK && offset == 0) {
                unsigned live;
                int error = block_dir_index(p, size, &end, &live);

                if (error != 0)
                        return error;
        } else if (magic != DIR2_DATA) {
                return EIO;
        }
        for (unsigned at = DIR2_HEADER; at < end;) {
                unsigned bytes, len;
                int error = dir_record(p, at, end, ip->mount->ftype, &bytes, &len);

                if (error != 0)
                        return error;
                if (len != 0) {
                        error = emit(walk, offset + at, offset + at + bytes,
                            xfs_be64(p + at), p + at + 9, len);
                        if (error != 0 || walk->stopped)
                                return error;
                }
                at += bytes;
        }
        return 0;
}
/*
 * The name hash shared by directories and attributes: rotate the running
 * value left by seven bits and fold in each byte.
 */
uint32_t
xfs_da_hash(const unsigned char *name, size_t len)
{
        uint32_t hash = 0;

        for (size_t i = 0; i < len; i++)
                hash = name[i] ^ (hash << 7 | hash >> 25);
        return hash;
}

/*
 * Check an intermediate dabtree block of the given size and level and
 * choose the child whose upper hash bound is the first at or above hash.
 * *child is zero when hash is above every bound.
 */
int
xfs_da_node(const unsigned char *p, unsigned size, unsigned level, uint32_t hash,
    uint32_t *child)
{
        unsigned count = xfs_be16(p + 12);
        uint32_t previous = 0;

        *child = 0;
        if (xfs_be16(p + 8) != DA_NODE || xfs_be16(p + 14) != level ||
            count == 0 || count > (size - DA_HEADER) / 8)
                return EIO;
        for (unsigned i = 0; i < count; i++) {
                const unsigned char *e = p + DA_HEADER + i * 8;
                uint32_t bound = xfs_be32(e);

                if (bound < previous || xfs_be32(e + 4) == 0)
                        return EIO;
                previous = bound;
                if (*child == 0 && bound >= hash)
                        *child = xfs_be32(e + 4);
        }
        return 0;
}

/*
 * Read a directory block through the metadata cache. The directory
 * rwlock serializes this with home writes, which invalidate the same
 * physical buffer before writing directly to the device.
 */
static int
dir_read(struct xfs_inode *ip, uint64_t lbn, unsigned char *p, unsigned size)
{
        struct xfs_extent ex = { 0 };

        for (unsigned i = 0; i < size; i += XFS_BLOCK_SIZE, lbn++) {
                struct buf *bp;
                int error;

                if ((ex.count == 0 || lbn - ex.start >= ex.count) &&
                    (error = xfs_find_extent(ip, lbn, &ex)) != 0)
                        return error;
                if (ex.count == 0 || ex.unwritten || ex.start > lbn ||
                    lbn - ex.start >= ex.count)
                        return EIO;
                error = xfs_bread(ip->mount, ex.disk + lbn - ex.start, &bp);
                if (error != 0)
                        return error;
                memcpy(p + i, bp->b_data, XFS_BLOCK_SIZE);
                brelse(bp);
        }
        return 0;
}

struct dir_probe {
        const unsigned char *name;
        size_t namelen;
        uint32_t hash;
        uint64_t ino;
        unsigned char *data;    /* the last data block read */
        uint64_t data_lbn;      /* its file block, or UINT64_MAX */
};

/*
 * Follow one index entry to its data entry. The address is the byte
 * offset in the data space in eight-byte units, and must land on the
 * start of a live entry.
 */
static int
probe_entry(struct xfs_inode *ip, struct dir_probe *probe, const unsigned char *block,
    unsigned end, uint32_t address)
{
        struct xfs_mount *xm = ip->mount;
        unsigned dbsize = XFS_BLOCK_SIZE << xm->dir_shift;
        uint64_t offset = (uint64_t)address * 8;
        unsigned at = (unsigned)(offset & (dbsize - 1)), bytes, len;
        const unsigned char *p = block;
        int error;

        if (p == NULL) {
                uint64_t lbn = (offset & ~(uint64_t)(dbsize - 1)) / XFS_BLOCK_SIZE;

                if (offset >= (uint64_t)ip->attr.va_size)
                        return EIO;
                if (probe->data_lbn != lbn) {
                        probe->data_lbn = UINT64_MAX;
                        error = dir_read(ip, lbn, probe->data, dbsize);
                        if (error != 0)
                                return error;
                        if (xfs_be32(probe->data) != DIR2_DATA)
                                return EIO;
                        probe->data_lbn = lbn;
                }
                p = probe->data;
                end = dbsize;
        } else if (offset >= dbsize) {
                return EIO;
        }
        if (at < DIR2_HEADER || at >= end ||
            (error = dir_record(p, at, end, xm->ftype, &bytes, &len)) != 0 ||
            len == 0)
                return EIO;
        if (len == probe->namelen && memcmp(p + at + 9, probe->name, len) == 0) {
                probe->ino = xfs_be64(p + at);
                if (probe->ino == 0 ||
                    xfs_da_hash(p + at + 9, len) != probe->hash)
                        return EIO;
        }
        return 0;
}

/*
 * Check a hash-ordered index of count entries and probe every live entry
 * with the wanted hash. *tail reports whether the last entry has that
 * hash, so the run may continue in the right sibling.
 */
static int
probe_index(struct xfs_inode *ip, struct dir_probe *probe, const unsigned char *ents,
    unsigned count, unsigned stale, const unsigned char *block, unsigned end,
    int *tail)
{
        uint32_t previous = 0;
        unsigned unused = 0;

        *tail = 0;
        for (unsigned i = 0; i < count; i++) {
                uint32_t hash = xfs_be32(ents + i * 8);
                uint32_t address = xfs_be32(ents + i * 8 + 4);
                int error;

                if (hash < previous)
                        return EIO;
                previous = hash;
                if (address == 0) {
                        unused++;
                        continue;
                }
                if (hash != probe->hash || probe->ino != 0)
                        continue;
                error = probe_entry(ip, probe, block, end, address);
                if (error != 0)
                        return error;
        }
        if (unused != stale)
                return EIO;
        *tail = count != 0 && previous == probe->hash;
        return 0;
}

/* Find a name in a block, leaf or node directory through its hash index. */
static int
indexed_lookup(struct xfs_inode *ip, struct dir_probe *probe)
{
        struct xfs_mount *xm = ip->mount;
        unsigned dbsize = XFS_BLOCK_SIZE << xm->dir_shift;
        uint64_t size = (uint64_t)ip->attr.va_size;
        uint64_t leaf_lbn = XFS_DIR_SPACE / XFS_BLOCK_SIZE;
        uint64_t lbn = leaf_lbn;
        unsigned char *p;
        unsigned level = 0, depth = 0, hops = 0;
        int error, tail;

        if ((size % dbsize) != 0 || size == 0 || size > XFS_DIR_SPACE)
                return EIO;
        p = kmem_alloc(dbsize, KM_SLEEP);
        probe->data = kmem_alloc(dbsize, KM_SLEEP);
        probe->data_lbn = UINT64_MAX;
        if (size == dbsize) {
                unsigned end, live;

                /*
                 * A block directory keeps its index at the end of the block.
                 * A leaf directory may also have just one data block.
                 */
                error = dir_read(ip, 0, p, dbsize);
                if (error == 0 && xfs_be32(p) == DIR2_DATA)
                        goto indexed;
                if (error == 0 && xfs_be32(p) != DIR2_BLOCK)
                        error = EIO;
                if (error == 0)
                        error = block_dir_index(p, dbsize, &end, &live);
                if (error == 0)
                        error = probe_index(ip, probe, p + end,
                            (dbsize - 8 - end) / 8, xfs_be32(p + dbsize - 4),
                            p, end, &tail);
                goto out;
        }
indexed:
        for (;;) {
                uint32_t child;

                if ((error = dir_read(ip, lbn, p, dbsize)) != 0)
                        goto out;
                if (xfs_be16(p + 8) != DA_NODE)
                        break;
                if (depth == 0)
                        level = xfs_be16(p + 14);
                if (level == 0 || level >= DA_MAXDEPTH || depth++ >= DA_MAXDEPTH) {
                        error = EIO;
                        goto out;
                }
                if ((error = xfs_da_node(p, dbsize, level, probe->hash,
                    &child)) != 0 || child == 0)
                        goto out;
                if (child < leaf_lbn || child >= 2 * leaf_lbn ||
                    (child & ((1u << xm->dir_shift) - 1)) != 0) {
                        error = EIO;
                        goto out;
                }
                lbn = child;
                level--;
        }
        if (level != 0) {
                error = EIO;
                goto out;
        }
        for (;;) {
                unsigned magic = xfs_be16(p + 8);
                unsigned count = xfs_be16(p + 12), stale = xfs_be16(p + 14);
                unsigned limit = dbsize - DA_HEADER;
                uint32_t next = xfs_be32(p);

                if (magic == DIR2_LEAF1 && depth == 0) {
                        /* The single leaf ends with the best-free table. */
                        uint32_t bests = xfs_be32(p + dbsize - 4);

                        if (bests > (dbsize - DA_HEADER - 4) / 2) {
                                error = EIO;
                                goto out;
                        }
                        limit -= 4 + bests * 2;
                        next = 0;
                } else if (magic != DIR2_LEAFN) {
                        error = EIO;
                        goto out;
                }
                if (count > limit / 8 || stale > count) {
                        error = EIO;
                        goto out;
                }
                error = probe_index(ip, probe, p + DA_HEADER, count, stale,
                    NULL, 0, &tail);
                if (error != 0 || probe->ino != 0 || !tail || next == 0)
                        goto out;
                /* Equal hashes continue in the right sibling leaf. */
                if (++hops > 1024 || next < leaf_lbn || next >= 2 * leaf_lbn ||
                    next == lbn) {
                        error = EIO;
                        goto out;
                }
                lbn = next;
                if ((error = dir_read(ip, lbn, p, dbsize)) != 0)
                        goto out;
        }
out:
        kmem_free(probe->data, dbsize);
        kmem_free(p, dbsize);
        return error;
}


static int
mapped_dir(struct xfs_inode *ip, struct dir_walk *walk)
{
        unsigned dbsize = XFS_BLOCK_SIZE << ip->mount->dir_shift;
        uint64_t limit = (uint64_t)ip->attr.va_size, offset = 0;
        unsigned char *p;
        int error = 0;

        if ((limit % dbsize) != 0 || limit == 0 || limit > XFS_DIR_SPACE)
                return EIO;
        if (walk->uio != NULL)
                offset = (uint64_t)walk->uio->uio_offset & ~(uint64_t)(dbsize - 1);
        p = kmem_alloc(dbsize, KM_SLEEP);
        while (offset < limit) {
                struct xfs_extent ex;
                uint64_t logical = offset / XFS_BLOCK_SIZE;

                error = xfs_find_extent(ip, logical, &ex);
                if (error != 0 || ex.count == 0)
                        break;
                if (ex.start > logical) {
                        if (offset == 0 && logical == 0) {
                                error = EIO;
                                break;
                        }
                        if (ex.start >= limit / XFS_BLOCK_SIZE)
                                break;
                        if ((ex.start & ((1u << ip->mount->dir_shift) - 1)) != 0) {
                                error = EIO;
                                break;
                        }
                        offset = ex.start * XFS_BLOCK_SIZE;
                        continue;
                }
                error = dir_read(ip, logical, p, dbsize);
                if (error != 0 ||
                    (error = dir_block(ip, walk, p, offset, dbsize)) != 0 ||
                    walk->stopped)
                        break;
                offset += dbsize;
        }
        kmem_free(p, dbsize);
        return error;
}

static int
walk_dir(struct vnode *vp, struct dir_walk *walk)
{
        struct xfs_inode *ip = vp->v_data;

        if (vp->v_type != VDIR)
                return ENOTDIR;
        return ip->format == XFS_LOCAL ? short_dir(ip, walk) : mapped_dir(ip, walk);
}

int
xfs_lookup(struct vnode *vp, const char *name, struct vnode **vpp,
    struct cred *cr)
{
        struct xfs_inode *ip = vp->v_data;
        size_t len = strlen(name);
        uint64_t ino;
        int error = VOP_ACCESS(vp, VEXEC, cr);

        if (error != 0)
                return error;
        if (vp->v_type != VDIR)
                return ENOTDIR;
        if (len == 0 || len > 255)
                return ENOENT;
        /* A writer changes the directory under its rwlock. */
        mraccess(&ip->rwlock);
        if (ip->format == XFS_LOCAL) {
                struct dir_walk walk = { .name = name, .namelen = len };

                error = short_dir(ip, &walk);
                ino = walk.ino;
        } else {
                struct dir_probe probe = {
                        .name = (const unsigned char *)name,
                        .namelen = len,
                        .hash = xfs_da_hash((const unsigned char *)name, len)
                };

                error = indexed_lookup(ip, &probe);
                ino = probe.ino;
        }
        mrunlock(&ip->rwlock);
        if (error != 0)
                return error;
        return ino != 0 ? xfs_vget(ip->mount, ino, vpp) : ENOENT;
}

int
xfs_readdir(struct vnode *vp, struct uio *uio, int *eofp,
    struct cred *cr __unused)
{
        struct dir_walk walk = { .uio = uio };
        int error;

        if (uio->uio_offset < 0)
                return EINVAL;
        mraccess(&((struct xfs_inode *)vp->v_data)->rwlock);
        error = walk_dir(vp, &walk);
        mrunlock(&((struct xfs_inode *)vp->v_data)->rwlock);
        *eofp = error == 0 && !walk.stopped;
        return error;
}
