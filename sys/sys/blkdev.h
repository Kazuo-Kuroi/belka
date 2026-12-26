/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * Block devices, as file systems will see them: a named array of
 * fixed-size sectors with read, write, and flush.
 *
 * blkdev_strategy() starts a transfer described by a struct buf
 * (<sys/buf.h>) and returns; the transfer ends with biodone(). It maps
 * a partition's sectors onto its disk and splits a transfer larger than
 * the disk's limit into pieces, all started at once, so a driver with a
 * strategy routine (bo_strategy) has several in flight. A driver
 * without one is called synchronously for each piece (bo_read,
 * bo_write). blkdev_read() and blkdev_write() are a transfer waited
 * for.
 *
 * Every operation returns 0 or an errno value. Buffers may be anywhere
 * in kernel virtual memory. blkdev_strategy() and the synchronous calls
 * in thread context only; a driver's bo_strategy may wait for room in
 * its queues, but not for the transfer.
 */

#ifndef _SYS_BLKDEV_H_
#define _SYS_BLKDEV_H_

#include <stddef.h>
#include <stdint.h>

#define BLKDEV_NAMELEN  16
#define BLKDEV_MAX      64              /* disks and their partitions */

struct blkdev;
struct buf;

struct blkdev_ops {
        int     (*bo_read)(struct blkdev *, uint64_t, void *, size_t);
        int     (*bo_write)(struct blkdev *, uint64_t, const void *, size_t);
        int     (*bo_flush)(struct blkdev *);
        /*
         * Start bp (b_dev this disk, within its limits); biodone() it
         * when done. NULL: bo_read and bo_write, waited for.
         */
        void    (*bo_strategy)(struct blkdev *, struct buf *);
};

enum blkdev_claim {
        BLKDEV_UNCLAIMED,
        BLKDEV_IN_USE,          /* a mounted filesystem or swap */
        BLKDEV_EXCLUSIVE,       /* also excludes raw reads */
        BLKDEV_RAW_READ,
        BLKDEV_RAW_WRITE
};

struct blkdev {
        char                    bd_name[BLKDEV_NAMELEN];
        uint32_t                bd_secsize;
        uint64_t                bd_nsectors;
        size_t                  bd_maxio;       /* default bytes per request */
        size_t                  bd_maxread;     /* read limit override, or zero */
        int                     bd_readonly;
        const struct blkdev_ops *bd_ops;
        void                    *bd_softc;
        struct blkdev           *bd_parent;     /* a partition's disk, or NULL */
        uint64_t                bd_start;       /* its first sector there */
        enum blkdev_claim       bd_claim;
        unsigned                bd_raw_readers;
        int                     bd_scanned;     /* its partitions looked for */
        uint32_t                bd_resets;      /* its driver reset it (AHCI) */
};

/* Register bd under a name built from prefix and a unit number. */
int blkdev_register(struct blkdev *, const char *);
/* Register bd under the name it already has (bd_name). */
int blkdev_register_name(struct blkdev *);

/*
 * Partitions (kern/subr_gpt.c): read each disk's GUID partition table
 * and register its partitions as disk p N (nvd0p1, vd3p2), after
 * every disk, once the drivers have attached.
 */
void blkdev_scan_partitions(void);
/* A disk registered after that scan: its partitions, registered too. */
void blkdev_disk_added(struct blkdev *);
/* The registry and the scan (kern/subr_blkdev.c, subr_gpt.c), at boot. */
void blkdev_init(void);
void blkdev_gpt_init(void);

/*
 * The partitions disk's table has, without registering them, or -1 if
 * it has no good table; *backup says whether the backup was read.
 */
int blkdev_gpt_probe(struct blkdev *, int *);
struct blkdev *blkdev_lookup(const char *);
struct blkdev *blkdev_index(int);
struct vnode;
struct blkdev *devfs_blkdev(struct vnode *);  /* fs/devfs */

/*
 * How long a driver waits for one command, in clock ticks (30 s), before
 * it gives up and recovers the device; the self-tests shorten it.
 */
extern long blkdev_timeout;

/*
 * For the self-tests of that recovery: while nonzero, a driver loses the
 * next completion it sees (counting this down), as if the device had
 * never sent it.
 */
extern volatile uint32_t blkdev_lose;
int blkdev_lose_one(void);
/*
 * For the self-test: the next blkdev_badlba queued transfers are sent to
 * a sector past the end of the disk, so that the device fails them
 * (AHCI's NCQ error recovery). Counted down by blkdev_badlba_one.
 */
extern volatile uint32_t blkdev_badlba;
int blkdev_badlba_one(void);

/*
 * Serialize use of a registered device and its overlapping aliases.
 * Claims are held by the caller across I/O. Low-level I/O does not
 * acquire claims, since partition and buffer-cache I/O run under a
 * claim on behalf of their caller.
 */
int blkdev_claim(struct blkdev *, enum blkdev_claim);
void blkdev_unclaim(struct blkdev *, enum blkdev_claim);

/* Range-checked operations; nsec sectors starting at sector. */
static inline size_t
blkdev_read_maxio(const struct blkdev *bd)
{
        return bd->bd_maxread != 0 ? bd->bd_maxread : bd->bd_maxio;
}

void blkdev_strategy(struct buf *);
int blkdev_read(struct blkdev *, uint64_t, void *, size_t);
int blkdev_write(struct blkdev *, uint64_t, const void *, size_t);
/* Return EOPNOTSUPP if the driver cannot confirm durability. */
int blkdev_flush(struct blkdev *);

#endif /* _SYS_BLKDEV_H_ */
