/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-08
 * SPDX-License-Identifier: MIT
 */
#ifndef XFS_NATIVE_CHECK_H
#define XFS_NATIVE_CHECK_H

#include <stddef.h>
#include <stdint.h>

struct native_file {
        const unsigned char *inode;
        uint64_t ino, parent, named_by, links;
        unsigned visited;
};

struct native_catalog {
        struct native_file *files;
        size_t count, capacity;
        uint64_t root, internal[4];
        unsigned ftype;
};

struct native_dir_block {
        const unsigned char *data;
        uint64_t logical;
        int indexed;
};

enum { NATIVE_DIR_TYPE = 0040000 };

static inline unsigned
native_type(const struct native_file *file)
{
        return (unsigned)file->inode[2] << 8 & 0170000;
}

void *xfs_check_grow(void *, size_t *, size_t);
void xfs_check_directory(struct native_catalog *, struct native_file *,
    struct native_dir_block *, size_t);
void xfs_check_connectivity(struct native_catalog *);

#endif
