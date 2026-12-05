/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* Walk V2 data entries. Leaf and node indexes do not contain names. */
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
xfs_empty_block_dir(const unsigned char *p, unsigned ftype, uint64_t self, uint64_t *parent)
{
        unsigned end, live, dot = 0, dotdot = 0;
        const unsigned tail = XFS_BLOCK_SIZE - 8;

        if (xfs_be32(p) != DIR2_BLOCK || block_dir_index(p, XFS_BLOCK_SIZE, &end, &live) != 0 ||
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
                for (unsigned i = 0; i < dbsize; i += XFS_BLOCK_SIZE, logical++) {
                        if (logical - ex.start >= ex.count &&
                            (error = xfs_find_extent(ip, logical, &ex)) != 0)
                                break;
                        if (ex.count == 0 || ex.unwritten || ex.start > logical) {
                                error = EIO;
                                break;
                        }
                        error = xfs_read_block(ip->mount,
                            ex.disk + logical - ex.start, p + i);
                        if (error != 0)
                                break;
                }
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
        struct dir_walk walk = { .name = name, .namelen = strlen(name) };
        int error = VOP_ACCESS(vp, VEXEC, cr);

        if (error == 0)
                error = walk_dir(vp, &walk);
        if (error != 0)
                return error;
        return walk.ino != 0 ? xfs_vget(ip->mount, walk.ino, vpp) : ENOENT;
}

int
xfs_readdir(struct vnode *vp, struct uio *uio, int *eofp,
    struct cred *cr __unused)
{
        struct dir_walk walk = { .uio = uio };
        int error;

        if (uio->uio_offset < 0)
                return EINVAL;
        error = walk_dir(vp, &walk);
        *eofp = error == 0 && !walk.stopped;
        return error;
}
