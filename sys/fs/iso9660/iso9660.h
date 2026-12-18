/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

#ifndef _FS_ISO9660_ISO9660_H_
#define _FS_ISO9660_ISO9660_H_

#include <stdint.h>

#include <sys/pathname.h>
#include <sys/synch.h>
#include <sys/vnode.h>

#define ISO_SECTOR      2048
#define ISO_NAMEMAX     255
#define ISO_HASH_SIZE   64
#define ISO_DIR         0x02
#define ISO_MULTI       0x80

struct iso_mount {
        struct vfs              *im_vfs;
        struct blkdev           *im_dev;
        uint64_t                im_size;
        uint32_t                im_block;
        uint32_t                im_io;
        int                     im_susp;
        int                     im_skip;
        struct mutex            im_lock;        /* vnode hash only */
        struct vnode            *im_root;
        struct iso_node         *im_hash[ISO_HASH_SIZE];
};

struct iso_record {
        uint64_t                ir_offset;
        uint32_t                ir_size;
        unsigned int            ir_flags;
        int                     ir_unsupported;
        struct timespec         ir_time;
};

struct iso_extent {
        uint64_t                ix_start;        /* file offset */
        uint64_t                ix_offset;       /* volume offset */
};

struct iso_entry {
        struct iso_record       ie_record;
        uint64_t                ie_diroff;       /* first record in directory */
        uint64_t                ie_size;
        uint64_t                ie_blocks;       /* 512-byte blocks */
        size_t                  ie_sections;
        uint64_t                ie_id;
        enum vtype              ie_type;
        mode_t                  ie_mode;
        uid_t                   ie_uid;
        gid_t                   ie_gid;
        nlink_t                 ie_nlink;
        struct timespec         ie_atime, ie_mtime, ie_ctime;
        char                    ie_name[ISO_NAMEMAX + 1];
        char                    ie_link[MAXPATHLEN];
};

struct iso_rr {
        struct iso_entry        *rr_entry;
        uint32_t                rr_child, rr_parent, rr_serial;
        size_t                  rr_namelen, rr_linklen;
        int                     rr_nm, rr_nm_more;
        int                     rr_sl, rr_sl_more, rr_component_more;
        int                     rr_hidden, rr_posix, rr_er, rr_sparse;
        int                     rr_names;
};

int iso_read(const struct iso_mount *, uint64_t, void *, size_t);
int iso_probe(struct iso_mount *, struct iso_entry *);
int iso_dirnext(const struct iso_mount *, const struct iso_record *, uint64_t *,
    struct iso_entry *);
int iso_load_extents(const struct iso_mount *, const struct iso_record *,
    struct iso_entry *, struct iso_extent **);
int iso_dual32(const uint8_t *, uint32_t *);
int iso_date(const uint8_t *, int, struct timespec *);
int iso_rr_read(const struct iso_mount *, const uint8_t *, size_t,
    struct iso_rr *);

#endif
