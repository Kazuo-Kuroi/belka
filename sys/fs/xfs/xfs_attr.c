/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-05
 * SPDX-License-Identifier: MIT
 */

/*
 * Read-only V4 extended attribute lookup: short form in the inode, then
 * leaf and node blocks in the attribute fork, with values stored in the
 * entry or in remote blocks. See doc/design/xfs-v4.md.
 */
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/systm.h>

#include "fs/xfs/xfs.h"

#define ATTR_LEAF_MAGIC 0xfbee
#define DA_NODE_MAGIC   0xfebe
#define ATTR_LOCAL      0x01
#define ATTR_HEADER     32
#define DA_MAXDEPTH     5
/* Values larger than this are refused rather than read. */
#define ATTR_VALUE_MAX  65536

struct attr_query {
        unsigned ns;
        const unsigned char *name;
        size_t namelen;
        uint32_t hash;
        unsigned char *buf;
        size_t buflen, valuelen;
        int found;
};

static void
deliver(struct attr_query *q, size_t at, const unsigned char *p, size_t n)
{
        if (q->buf != NULL && at < q->buflen)
                memcpy(q->buf + at, p, n < q->buflen - at ? n : q->buflen - at);
}

static int
attr_block(struct xfs_inode *ip, uint32_t lbn, unsigned char *dst)
{
        struct xfs_fork fork = {
                ip->fork + ip->fork_size, ip->anextents, ip->afork_size,
                ip->aformat
        };
        struct xfs_extent ex;
        int error = xfs_fork_extent(ip->mount, &fork, lbn, &ex);

        if (error != 0)
                return error;
        if (ex.count == 0 || ex.start > lbn || ex.unwritten)
                return EIO;
        return xfs_read_block(ip->mount, ex.disk + lbn - ex.start, dst);
}

static int
short_form(struct xfs_inode *ip, struct attr_query *q)
{
        const unsigned char *p = ip->fork + ip->fork_size;
        unsigned size, count, at = 4;

        if (ip->afork_size < 4)
                return EIO;
        size = xfs_be16(p);
        count = p[2];
        if (size < 4 || size > ip->afork_size)
                return EIO;
        for (unsigned i = 0; i < count; i++) {
                unsigned namelen, valuelen;

                if (size - at < 3)
                        return EIO;
                namelen = p[at];
                valuelen = p[at + 1];
                if (namelen == 0 || size - at - 3 < namelen + valuelen)
                        return EIO;
                if (!q->found && p[at + 2] == q->ns && namelen == q->namelen &&
                    memcmp(p + at + 3, q->name, namelen) == 0) {
                        q->found = 1;
                        q->valuelen = valuelen;
                        deliver(q, 0, p + at + 3 + namelen, valuelen);
                }
                at += 3 + namelen + valuelen;
        }
        return at == size ? 0 : EIO;
}

/* Remote values have no header in V4 and fill whole attribute blocks. */
static int
remote_value(struct xfs_inode *ip, struct attr_query *q, uint32_t lbn,
    uint32_t length, unsigned char *scratch)
{
        if (lbn == 0 || length == 0 || length > ATTR_VALUE_MAX)
                return EIO;
        for (uint32_t done = 0; done < length; done += XFS_BLOCK_SIZE, lbn++) {
                uint32_t n = length - done;
                int error;

                if (lbn == 0)
                        return EIO;
                if ((error = attr_block(ip, lbn, scratch)) != 0)
                        return error;
                deliver(q, done, scratch, n < XFS_BLOCK_SIZE ? n : XFS_BLOCK_SIZE);
        }
        q->valuelen = length;
        q->found = 1;
        return 0;
}

/*
 * Search one leaf block. *next is set to the right sibling when the run
 * of matching hashes reaches the end of the block, else to zero.
 */
static int
leaf_block(struct xfs_inode *ip, struct attr_query *q, unsigned char *p,
    uint32_t *next)
{
        unsigned count = xfs_be16(p + 12);
        unsigned low = ATTR_HEADER + count * 8;
        uint32_t previous = 0;
        unsigned char *scratch;

        *next = 0;
        if (xfs_be16(p + 8) != ATTR_LEAF_MAGIC || xfs_be16(p + 10) != 0 ||
            count > (XFS_BLOCK_SIZE - ATTR_HEADER) / 8)
                return EIO;
        for (unsigned i = 0; i < count; i++) {
                const unsigned char *e = p + ATTR_HEADER + i * 8;
                uint32_t hash = xfs_be32(e);
                unsigned at = xfs_be16(e + 4), flags = e[6];
                const unsigned char *name;
                unsigned namelen;

                if (hash < previous || at < low || at >= XFS_BLOCK_SIZE ||
                    (at & 3) != 0)
                        return EIO;
                previous = hash;
                if (hash != q->hash || (flags & ~ATTR_LOCAL) != q->ns)
                        continue;
                if (flags & ATTR_LOCAL) {
                        unsigned valuelen;

                        if (XFS_BLOCK_SIZE - at < 3)
                                return EIO;
                        valuelen = xfs_be16(p + at);
                        namelen = p[at + 2];
                        name = p + at + 3;
                        if (namelen == 0 ||
                            XFS_BLOCK_SIZE - at - 3 < namelen + valuelen)
                                return EIO;
                        if (namelen != q->namelen ||
                            memcmp(name, q->name, namelen) != 0)
                                continue;
                        q->found = 1;
                        q->valuelen = valuelen;
                        deliver(q, 0, name + namelen, valuelen);
                        return 0;
                }
                if (XFS_BLOCK_SIZE - at < 9)
                        return EIO;
                namelen = p[at + 8];
                name = p + at + 9;
                if (namelen == 0 || XFS_BLOCK_SIZE - at - 9 < namelen)
                        return EIO;
                if (namelen != q->namelen || memcmp(name, q->name, namelen) != 0)
                        continue;
                scratch = kmem_alloc(XFS_BLOCK_SIZE, KM_SLEEP);
                {
                        int error = remote_value(ip, q, xfs_be32(p + at),
                            xfs_be32(p + at + 4), scratch);

                        kmem_free(scratch, XFS_BLOCK_SIZE);
                        return error;
                }
        }
        if (count != 0 && previous == q->hash)
                *next = xfs_be32(p);
        return 0;
}

static int
block_form(struct xfs_inode *ip, struct attr_query *q)
{
        unsigned char *p = kmem_alloc(XFS_BLOCK_SIZE, KM_SLEEP);
        uint32_t lbn = 0, next;
        unsigned level = 0, depth = 0, hops = 0;
        int error;

        for (;;) {
                if ((error = attr_block(ip, lbn, p)) != 0)
                        break;
                if (xfs_be16(p + 8) != DA_NODE_MAGIC)
                        break;
                if (depth == 0)
                        level = xfs_be16(p + 14);
                if (level == 0 || level >= DA_MAXDEPTH || depth++ >= DA_MAXDEPTH) {
                        error = EIO;
                        break;
                }
                if ((error = xfs_da_node(p, XFS_BLOCK_SIZE, level, q->hash,
                    &lbn)) != 0 ||
                    lbn == 0)
                        break;
                level--;
        }
        if (error != 0 || (depth != 0 && lbn == 0))
                goto out;
        if (level != 0) {
                error = EIO;
                goto out;
        }
        /* Equal hashes may continue into the right sibling. */
        while ((error = leaf_block(ip, q, p, &next)) == 0 && !q->found &&
            next != 0) {
                if (++hops > 1024 || next == lbn) {
                        error = EIO;
                        break;
                }
                lbn = next;
                if ((error = attr_block(ip, lbn, p)) != 0)
                        break;
        }
out:
        kmem_free(p, XFS_BLOCK_SIZE);
        return error;
}

/*
 * Copy up to buflen bytes of the value of the attribute with the given
 * name and namespace flags (0 user, 2 trusted, 4 secure) and return its
 * full length. ENOENT means the inode has no such attribute.
 */
int
xfs_attr_get(struct xfs_inode *ip, unsigned ns, const char *name, void *buf,
    size_t buflen, size_t *valuelen)
{
        struct attr_query q = {
                .ns = ns,
                .name = (const unsigned char *)name,
                .namelen = strlen(name),
                .buf = buf,
                .buflen = buflen
        };
        int error;

        if (q.namelen == 0 || q.namelen > 255)
                return EINVAL;
        if (ip->afork_size == 0)
                return ENOENT;
        q.hash = xfs_da_hash(q.name, q.namelen);
        error = ip->aformat == XFS_LOCAL ? short_form(ip, &q) :
            block_form(ip, &q);
        if (error != 0)
                return error;
        if (!q.found)
                return ENOENT;
        *valuelen = q.valuelen;
        return 0;
}

/*
 * Access control lists are permission inputs Belka does not evaluate yet,
 * so refuse an inode that carries an access list. A default list only
 * shapes files created later, which a read-only mount never does.
 */
int
xfs_attr_check(struct xfs_inode *ip)
{
        size_t length;
        int error = xfs_attr_get(ip, XFS_ATTR_ROOT, "SGI_ACL_FILE", NULL, 0,
            &length);

        if (error == ENOENT)
                return 0;
        return error == 0 ? EOPNOTSUPP : error;
}
