/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */
#ifndef _FS_XFS_XFS_H_
#define _FS_XFS_XFS_H_

#include <sys/synch.h>
#include <sys/vnode.h>

#include "fs/xfs/xfs_format.h"

struct buf;

#define XFS_DIR_SPACE   (UINT64_C(1) << 35)
#define XFS_HASH_SIZE   64
#define XFS_SYMLINK_MAX  1024

struct blkdev;

struct xfs_args {
        struct blkdev *dev;
        int rdonly;
        int recover;                    /* replay a dirty journal first */
        int writer;                     /* opt into the experimental geometry */
};

/* The journal of a writable mount. Commits are serialized by lock. */
struct xfs_live_log {
        struct mutex lock;
        struct mutex rename;            /* one rename at a time: no loops */
        uint64_t head;                  /* next basic block, as cycle * ring + offset */
        uint64_t last_lsn;              /* the newest record */
        uint64_t log_first, log_sectors; /* the ring, in device sectors */
        uint32_t ring, record_size, tid;
        unsigned alignment;             /* log sector size in bytes */
        unsigned last_blocks;           /* basic blocks of the newest record */
        int failed;                     /* an append or home write failed */
        int orphaned;                   /* inactivation left an inode for recovery */
        unsigned char *record;
};

struct xfs_mount {
        struct blkdev *dev;
        struct vfs *vfs;
        struct mutex lock;
        struct xfs_inode *inodes[XFS_HASH_SIZE];
        struct xfs_live_log *log;       /* NULL on a read-only mount */
        uint64_t blocks, root, log_start, icount, ifree, fdblocks;
        uint32_t agblocks, agcount, log_blocks, sector_size, inode_size;
        uint8_t ag_shift, inop_shift, dir_shift, ftype, lazy_counts, inode_align;
        uint8_t uuid[16];
        int native;                     /* private BLKX format */
};

enum xfs_fork_format {
        XFS_DEV = 0,
        XFS_LOCAL = 1,
        XFS_EXTENTS = 2,
        XFS_BTREE = 3
};

struct xfs_fork {
        const unsigned char *p;
        uint32_t nextents;
        uint16_t size;
        uint8_t format;
};

/*
 * fork holds the whole literal area. The data fork fills its first
 * fork_size bytes. A nonzero afork_size places the attribute fork at
 * fork + fork_size; its records are decoded on demand by xfs_attr.c.
 */
struct xfs_inode {
        struct xfs_mount *mount;
        struct mrlock rwlock;           /* a regular file's size and data fork */
        struct xfs_inode *next;
        struct vnode *vp;
        struct vattr attr;
        volatile uint64_t read_ahead;   /* expected page and sequential streak */
        volatile uint64_t ra_end;       /* first page not yet read ahead */
        volatile uint64_t fault_next;   /* window after the last fault's */
        uint32_t nextents, anextents;
        uint16_t fork_size, afork_size, literal_size;
        uint8_t format, aformat;
        unsigned char fork[];
};

struct xfs_extent {
        uint64_t start, disk;
        uint32_t count;
        int unwritten;
};

static inline void
xfs_decode_extent(const unsigned char *p, struct xfs_extent *extent)
{
        uint64_t hi = xfs_be64(p), lo = xfs_be64(p + 8);

        extent->unwritten = (int)(hi >> 63);
        extent->start = (hi >> 9) & ((UINT64_C(1) << 54) - 1);
        extent->disk = ((hi & 511) << 43) | (lo >> 21);
        extent->count = (uint32_t)(lo & ((1u << 21) - 1));
}

int xfs_super(struct xfs_mount *);
int xfs_time_fits(const struct xfs_mount *, const struct timespec *);
int xfs_inode_time(const struct xfs_mount *, const unsigned char *, struct timespec *);
int xfs_clean_log(struct xfs_mount *);
/*
 * The writable mount's journal. Open requires a clean journal. Commit,
 * under log->lock, appends one checkpoint whose home writes the caller
 * makes durable before the next commit. When order_data is set, the
 * commit also makes prior data writes durable before publishing its header.
 * Close appends a clean record when asked and frees the state.
 */
int xfs_log_open(struct xfs_mount *);
int xfs_log_open_min(struct xfs_mount *, unsigned);
int xfs_log_commit(struct xfs_mount *, const struct xfs_log_vector *, size_t, int order_data);
int xfs_log_close(struct xfs_mount *, int);
int xfs_log_mark_clean(struct xfs_mount *);
/* Inode updates through the journal. */
/* Bytes of inodes that stock V4 writers log together. */
#define XFS_INODE_CLUSTER 8192
struct xfs_inode_addr {
        uint64_t bno;                   /* linear block holding the inode */
        unsigned offset;                /* its byte offset in that block */
        uint64_t cluster;               /* first basic block of its cluster */
        unsigned cluster_blocks;        /* basic blocks in the cluster */
        unsigned cluster_offset;        /* its byte offset in the cluster */
};
int xfs_inode_home(struct xfs_mount *, uint64_t, struct xfs_inode_addr *);
int xfs_setattr_inode(struct xfs_inode *, const struct vattr *);
int xfs_write_inode(struct xfs_inode *, struct uio *, int, struct cred *);
int xfs_flush_pages(struct xfs_inode *);
int xfs_create_symlink(struct xfs_inode *, const char *, const struct vattr *, const char *,
    uint64_t *);
int xfs_create_inode(struct xfs_inode *, const char *, const struct vattr *, uint64_t *);
int xfs_remove_inode(struct xfs_inode *, const char *, struct xfs_inode *);
int xfs_rmdir_inode(struct xfs_inode *, const char *, struct xfs_inode *);
int xfs_link_inode(struct xfs_inode *, const char *, struct xfs_inode *);
int xfs_rename_inode(struct xfs_inode *, const char *, struct xfs_inode *, struct xfs_inode *,
    const char *, struct xfs_inode *);
int xfs_free_unlinked(struct xfs_inode *);

/*
 * Free-space changes inside one writer transaction, on one group: each
 * block is read once and logged as the 128-byte chunks that changed.
 */
#define XFS_ALLOC_BLOCKS 24             /* tree blocks one transaction may touch */
#define XFS_IALLOC_BLOCKS 12             /* inode B+tree blocks one transaction may touch */
struct xfs_alloc_rec {
        uint32_t start, count;
};
struct xfs_alloc_buf {
        uint64_t daddr;                 /* basic blocks */
        uint32_t agb;                   /* a tree block's group block */
        unsigned size, type;
        uint32_t dirty;                 /* changed 128-byte chunks */
        unsigned char format[XFS_BUF_FORMAT_BYTES(XFS_BLOCK_SIZE)];
        unsigned char data[XFS_BLOCK_SIZE];
};
struct xfs_alloc_trans {
        struct xfs_mount *xm;
        uint64_t base;                  /* the group's first linear block */
        uint32_t length;                /* blocks in the group */
        unsigned slots;                 /* AGFL entries */
        unsigned used;
        struct xfs_alloc_buf sb, agf, agfl;
        struct xfs_alloc_buf blocks[XFS_ALLOC_BLOCKS];
        /* The inode side, loaded by xfs_ialloc_begin(). */
        int has_agi;
        unsigned iused;
        struct xfs_alloc_buf agi;
        struct xfs_alloc_buf iblocks[XFS_IALLOC_BLOCKS];
};
int xfs_alloc_begin(struct xfs_alloc_trans *, struct xfs_mount *, uint32_t);
int xfs_alloc_free(struct xfs_alloc_trans *, uint32_t, uint32_t);
int xfs_alloc_alloc(struct xfs_alloc_trans *, uint32_t, uint32_t, uint32_t, uint32_t *,
    uint32_t *);
int xfs_alloc_aligned(struct xfs_alloc_trans *, uint32_t, uint32_t, uint32_t, uint32_t,
    uint32_t *);
int xfs_alloc_log(struct xfs_alloc_trans *, struct xfs_log_vector *, size_t, size_t *,
    size_t *);
int xfs_alloc_write_home(struct xfs_alloc_trans *);
int xfs_ialloc_begin(struct xfs_alloc_trans *);
int xfs_ialloc_take(struct xfs_alloc_trans *, uint32_t *);
int xfs_ialloc_give(struct xfs_alloc_trans *, uint32_t);
int xfs_ialloc_add(struct xfs_alloc_trans *, uint32_t);
uint32_t xfs_iunlink_head(const struct xfs_alloc_trans *, uint32_t);
void xfs_iunlink_set_head(struct xfs_alloc_trans *, uint32_t, uint32_t);
/* One-transaction frees and allocations, for tests and later callers. */
int xfs_free_extent(struct xfs_mount *, uint64_t, uint32_t);
int xfs_alloc_extent(struct xfs_mount *, uint64_t, uint32_t, uint32_t, uint64_t *, uint32_t *);

/* xfs_bmap.c: a data fork's extent records under edit in one transaction. */
#define XFS_BMAP_BUFS 6                 /* leaf blocks one edit reads or changes */
struct xfs_bmap_buf {
        uint64_t fsb, daddr;            /* daddr in basic blocks */
        int fresh, freed;
        unsigned char old[XFS_BLOCK_SIZE], data[XFS_BLOCK_SIZE];
        unsigned char format[XFS_BUF_FORMAT_BYTES(XFS_BLOCK_SIZE)];
};
struct xfs_bmap {
        struct xfs_mount *xm;
        unsigned fork_size, capacity, slots;    /* records in the inode, root slots */
        uint8_t format;
        unsigned n, max;
        struct xfs_extent *rec;         /* n records, room for max */
        unsigned nleaves;
        uint64_t *leaf;                 /* each leaf's block, in key order */
        unsigned *lcount;               /* and its records */
        int changed;                    /* [at, at + removed) became [at, at + added) */
        unsigned at, removed, added;
        unsigned nbufs;
        struct xfs_bmap_buf *buf[XFS_BMAP_BUFS];
        unsigned root_bytes;
        unsigned char *root;            /* the root in long form, for the log */
};
void xfs_encode_extent(unsigned char *, const struct xfs_extent *);
int xfs_log_changed_block(unsigned char *, size_t, uint64_t, unsigned, const unsigned char *,
    const unsigned char *, struct xfs_log_vector *, size_t *, size_t *);
int xfs_bmap_load(struct xfs_bmap *, struct xfs_mount *, const unsigned char *, unsigned);
void xfs_bmap_release(struct xfs_bmap *);
int xfs_bmap_map(struct xfs_bmap *, uint64_t, uint64_t, uint32_t);
int xfs_bmap_convert(struct xfs_bmap *, uint64_t, uint32_t);
int xfs_bmap_trim(struct xfs_bmap *, uint64_t, uint64_t *, uint32_t *);
int xfs_bmap_plan(struct xfs_bmap *, unsigned char *, struct xfs_alloc_trans *, int *,
    uint64_t);
int xfs_bmap_log(struct xfs_bmap *, struct xfs_log_vector *, size_t *, size_t *);
int xfs_bmap_write_home(struct xfs_bmap *);

static inline int
xfs_valid_symlink_target(const unsigned char *p, size_t n)
{
        for (size_t i = 0; i < n; i++)
                if (p[i] == 0)
                        return 0;
        return 1;
}

struct xfs_recovery {
        struct blkdev *dev;
        uint64_t blocks, log_first, log_sectors, marker_first;
        uint64_t head, tail, last_lsn;
        unsigned char uuid[16];
        unsigned log_sector_step, inode_size, inop_shift, ag_shift, dir_shift, ftype;
        uint32_t ag_blocks, ag_count, record_size, checkpoint_tid, format;
        size_t marker_sectors;
        int walked, attempted, needs_staging, tentative, pending_deferred;
        int lazy_counts, counts_staged, pending_orphans;
        int free_remaining;             /* intents left for another free batch */
        unsigned char marker[XFS_LOG_MAXHDR + XFS_BLOCK_SIZE];
};

struct xfs_log_region {
        struct xfs_log_region *next;
        size_t length, capacity;
        unsigned char bytes[];
};

typedef int (*xfs_recovery_checkpoint_fn)(void *, uint32_t,
    const struct xfs_log_region *);
struct xfs_recovery_write {
        uint64_t sector;
        size_t sectors;
        const void *data;
};

/*
 * Begin holds an exclusive device claim through validation and publication.
 * Write takes ascending, disjoint after-images from idempotent journal redo.
 * The caller must establish that no pending intents or orphan cleanup remain.
 * End releases the claim on either success or failure.
 */
int xfs_recovery_begin(struct xfs_mount *, struct xfs_recovery **);
/*
 * Like begin, but accept sectors of a record body that a crash left
 * unpublished just past the head; they are overwritten by the next append.
 */
int xfs_recovery_begin_unpublished(struct xfs_mount *, struct xfs_recovery **);
/*
 * Checkpoints are delivered in commit order. The callback may stage only
 * in memory, and its region pointers are valid only during the call.
 */
int xfs_recovery_walk(struct xfs_recovery *, xfs_recovery_checkpoint_fn, void *);
/* Test space for two records followed by a clean marker without writing. */
int xfs_recovery_check_followup(struct xfs_recovery *,
    const struct xfs_log_vector *, size_t, const struct xfs_log_vector *, size_t);
/*
 * Publish a validated deferred checkpoint under the current claim. The
 * vectors describe redo after-images and any intent work.
 * Restage the active log before home writes or the next checkpoint.
 */
int xfs_recovery_publish_checkpoint(struct xfs_recovery *,
    const struct xfs_log_vector *, size_t);
/*
 * Rebuild the same deferred vectors from the intact active window. The
 * planner must walk that window, stage in memory, and keep its vectors
 * valid until resume returns. A successful resume keeps the claim.
 */
typedef int (*xfs_recovery_rebuild_fn)(struct xfs_recovery *, void *,
    const struct xfs_log_vector **, size_t *);
int xfs_recovery_resume_checkpoint(struct xfs_mount *, xfs_recovery_rebuild_fn,
    void *, struct xfs_recovery **);
int xfs_recovery_write(struct xfs_recovery *, const struct xfs_recovery_write *,
    size_t);
void xfs_recovery_end(struct xfs_recovery *);
/* Stage ordinary buffer items under the recovery claim. */
struct xfs_replay_buffers;
int xfs_recovery_stage_buffers(struct xfs_recovery *, struct xfs_replay_buffers **);
const struct xfs_recovery_write *xfs_recovery_buffer_writes(
    const struct xfs_replay_buffers *, size_t *);
void xfs_recovery_free_buffers(struct xfs_replay_buffers *);
/*
 * Build an extent-free checkpoint. Vectors live in the returned plan. When
 * the pending intents do not fit in one journal record, the checkpoint
 * completes as many whole intents as fit and sets free_remaining; publish
 * it and call again for the rest.
 */
struct xfs_replay_free;
int xfs_recovery_prepare_free(struct xfs_recovery *, struct xfs_replay_free **,
    const struct xfs_log_vector **, size_t *);
void xfs_recovery_free_extent_plan(struct xfs_replay_free *);
/* Reclaim regular inodes with extent maps in retained chunks. */
struct xfs_replay_orphans;
int xfs_recovery_prepare_orphans(struct xfs_recovery *, struct xfs_replay_orphans **,
    const struct xfs_log_vector **, size_t *);
void xfs_recovery_free_orphan_plan(struct xfs_replay_orphans *);
/* Replay a dirty journal at mount time, under an exclusive claim. */
int xfs_recover(struct xfs_mount *);

int xfs_read_inode(struct xfs_mount *, uint64_t, struct xfs_inode **);
void xfs_free_inode(struct xfs_inode *);
int xfs_find_extent(struct xfs_inode *, uint64_t, struct xfs_extent *);
int xfs_fork_extent(struct xfs_mount *, const struct xfs_fork *, uint64_t,
    struct xfs_extent *);
#define XFS_ATTR_ROOT   0x02
#define XFS_ATTR_SECURE 0x04
int xfs_attr_get(struct xfs_inode *, unsigned, const char *, void *, size_t,
    size_t *);
int xfs_attr_check(struct xfs_inode *);
uint32_t xfs_da_hash(const unsigned char *, size_t);
int xfs_dir_block_find(const unsigned char *, unsigned, unsigned, const char *, unsigned,
    unsigned *, uint64_t *);
int xfs_dir_block_add(unsigned char *, unsigned, unsigned, const char *, unsigned, uint64_t,
    unsigned, unsigned *);
int xfs_dir_block_remove(unsigned char *, unsigned, unsigned, const char *, unsigned,
    uint64_t *);
int xfs_dir_block_from_short(const unsigned char *, unsigned, unsigned, uint64_t,
    unsigned char *, unsigned);
void xfs_dir_data_init(unsigned char *, unsigned);
unsigned xfs_dir_data_best(const unsigned char *);
int xfs_dir_data_add(unsigned char *, unsigned, unsigned, const char *, unsigned, uint64_t,
    unsigned, unsigned *);
int xfs_dir_data_remove(unsigned char *, unsigned, unsigned, unsigned);
int xfs_dir_block_to_leaf(unsigned char *, unsigned, unsigned, unsigned char *);
int xfs_dir_leaf_room(const unsigned char *, unsigned, unsigned);
int xfs_dir_leaf_count(const unsigned char *, unsigned);
unsigned xfs_dir_leaf_best(const unsigned char *, unsigned, unsigned);
void xfs_dir_leaf_set_best(unsigned char *, unsigned, unsigned, unsigned);
int xfs_dir_leaf_add(unsigned char *, unsigned, uint32_t, uint32_t);
int xfs_dir_leaf_remove(unsigned char *, unsigned, uint32_t, uint32_t);
uint32_t xfs_dir_leaf_entry(const unsigned char *, unsigned, uint32_t *);
int xfs_dir_leaf_add_best(unsigned char *, unsigned, unsigned);
int xfs_da_node(const unsigned char *, unsigned, unsigned, uint32_t, uint32_t *);
int xfs_bread(struct xfs_mount *, uint64_t, struct buf **);
int xfs_read_block(struct xfs_mount *, uint64_t, void *);
int xfs_read_blocks(struct xfs_mount *, uint64_t, uint32_t, void *);
int xfs_write_block(struct xfs_mount *, uint64_t, const void *);
int xfs_write_blocks(struct xfs_mount *, uint64_t, uint32_t, const void *);
int xfs_fsblock(struct xfs_mount *, uint64_t, uint32_t, uint64_t *);
struct buf;
int xfs_start_blocks(struct xfs_mount *, uint64_t, uint32_t, void *, int,
    struct buf *);
int xfs_vget(struct xfs_mount *, uint64_t, struct vnode **);
int xfs_lookup(struct vnode *, const char *, struct vnode **, struct cred *);
int xfs_readdir(struct vnode *, struct uio *, int *, struct cred *);
int xfs_empty_short_dir(const unsigned char *, size_t, uint64_t *);
int xfs_empty_block_dir(const unsigned char *, unsigned, unsigned, uint64_t, uint64_t *);

/* The state of an emptiness check over a leaf or node directory's blocks. */
struct xfs_empty_dir {
        uint64_t self, parent;
        uint64_t data_end;              /* end of the last data block */
        uint32_t dot, dotdot;           /* data addresses, in 8-byte units */
        unsigned indexed, leaves;
};
int xfs_empty_dir_block(const unsigned char *, unsigned, uint64_t, unsigned,
    struct xfs_empty_dir *);
int xfs_empty_dir_done(const struct xfs_empty_dir *);

#endif
