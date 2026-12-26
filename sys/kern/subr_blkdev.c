/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * Block device registry and range-checked I/O. See <sys/blkdev.h>.
 * Transfers larger than a device's read or write limit are split into
 * pieces started together. biodone() wakes a waiter or finishes a piece
 * itself, and leaves b_iodone callbacks to the biodone thread, so that
 * a driver may call it holding its own locks.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/blkdev.h>
#include <sys/buf.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/spinlock.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/trace.h>

#include <machine/atomic.h>

static struct blkdev *blkdevs[BLKDEV_MAX];
static int nblkdevs;
static struct mutex blkdev_lock;
static int blkdev_ready;

/* Raw buffers, and the transfers waiting for their b_iodone call. */
static struct kmem_zone *rbuf_zone;
static struct spinlock biod_lock;
static struct buf *biod_head, *biod_tail;
static struct sema biod_work;

static void biod(void *);

/*
 * The registry and the partition scan's lock, before any driver can
 * register a disk (a USB controller's thread among them), and the
 * biodone thread.
 */
void
blkdev_init(void)
{
        mutex_init(&blkdev_lock, "blkdev");
        rbuf_zone = kmem_zone_init(sizeof(struct buf), "rbuf");
        spinlock_init(&biod_lock, "biodone");
        sema_init(&biod_work, 0, "biodone");
        blkdev_gpt_init();
        blkdev_ready = 1;
        (void)kthread_create(biod, NULL, PRI_KERNEL, "biodone");
}

/* --- Raw buffers and their completion. --- */

void
bioinit(struct buf *bp)
{
        memset(bp, 0, sizeof(*bp));
        sema_init(&bp->b_iowait, 0, "biowait");
}

struct buf *
getrbuf(int kmflag)
{
        struct buf *bp = kmem_zone_alloc(rbuf_zone, kmflag);

        if (bp != NULL)
                bioinit(bp);
        return bp;
}

void
freerbuf(struct buf *bp)
{
        kmem_zone_free(rbuf_zone, bp);
}

/* The b_iodone calls, in the order the transfers finished. */
static void
biod(void *arg __unused)
{
        for (;;) {
                struct buf *bp;
                int s;

                psema(&biod_work);
                s = spin_lock(&biod_lock);
                bp = biod_head;
                biod_head = bp->b_ionext;
                if (biod_head == NULL)
                        biod_tail = NULL;
                spin_unlock(&biod_lock, s);
                bp->b_ionext = NULL;
                bp->b_iodone(bp);
        }
}

/* A piece is done: the whole transfer, once its last piece is. */
static void
bio_piecedone(struct buf *pb)
{
        if (atomic_add_32_nv(&pb->b_pending, -1) == 0)
                biodone(pb);
}

void
biodone(struct buf *bp)
{
        if ((bp->b_ioflags & BIO_PIECE) != 0) {
                struct buf *pb = bp->b_parent;
                int error = bp->b_error;

                freerbuf(bp);
                if (error != 0)
                        (void)atomic_cas_32((volatile uint32_t *)&pb->b_error,
                            0, (uint32_t)error);
                bio_piecedone(pb);
                return;
        }
        if (bp->b_error != 0 && bp->b_resid == 0)
                bp->b_resid = bp->b_bcount;
        atomic_or_32(&bp->b_ioflags, BIO_DONE);
        if (bp->b_iodone != NULL) {
                int s = spin_lock(&biod_lock);

                bp->b_ionext = NULL;
                if (biod_tail != NULL)
                        biod_tail->b_ionext = bp;
                else
                        biod_head = bp;
                biod_tail = bp;
                spin_unlock(&biod_lock, s);
                vsema(&biod_work);
                return;
        }
        vsema(&bp->b_iowait);
}

int
biowait(struct buf *bp)
{
        psema(&bp->b_iowait);
        return bp->b_error;
}

long blkdev_timeout = 30 * HZ;
volatile uint32_t blkdev_lose;
volatile uint32_t blkdev_badlba;

/* Whether name is prefix and a unit number, nothing more (not nvd0p1). */
static int
blkdev_is_unit(const char *name, const char *prefix)
{
        size_t n = strlen(prefix);

        if (strncmp(name, prefix, n) != 0 || name[n] == '\0')
                return 0;
        for (name += n; *name != '\0'; name++)
                if (*name < '0' || *name > '9')
                        return 0;
        return 1;
}

/* Add bd, naming it prefix and the next unit if prefix is not NULL. */
static int
blkdev_add(struct blkdev *bd, const char *prefix)
{
        if (!blkdev_ready)
                blkdev_init();
        mutex_lock(&blkdev_lock);
        if (nblkdevs == BLKDEV_MAX) {
                mutex_unlock(&blkdev_lock);
                return ENOSPC;
        }
        if (prefix != NULL) {
                int unit = 0;

                for (int i = 0; i < nblkdevs; i++)
                        if (blkdev_is_unit(blkdevs[i]->bd_name, prefix))
                                unit++;
                snprintf(bd->bd_name, sizeof(bd->bd_name), "%s%d", prefix,
                    unit);
        } else {
                for (int i = 0; i < nblkdevs; i++)
                        if (strcmp(blkdevs[i]->bd_name, bd->bd_name) == 0) {
                                mutex_unlock(&blkdev_lock);
                                return EEXIST;
                        }
        }
        bd->bd_claim = BLKDEV_UNCLAIMED;
        bd->bd_raw_readers = 0;
        blkdevs[nblkdevs++] = bd;
        mutex_unlock(&blkdev_lock);
        printf("%s: %ju sectors of %u bytes (%ju MB)%s\n", bd->bd_name,
            (uintmax_t)bd->bd_nsectors, bd->bd_secsize,
            (uintmax_t)(bd->bd_nsectors * bd->bd_secsize / (1024 * 1024)),
            bd->bd_readonly ? ", read-only" : "");
        return 0;
}

int
blkdev_register(struct blkdev *bd, const char *prefix)
{
        return blkdev_add(bd, prefix);
}

int
blkdev_register_name(struct blkdev *bd)
{
        return blkdev_add(bd, NULL);
}

struct blkdev *
blkdev_lookup(const char *name)
{
        struct blkdev *bd = NULL;

        if (!blkdev_ready)
                return NULL;
        mutex_lock(&blkdev_lock);
        for (int i = 0; i < nblkdevs; i++) {
                if (strcmp(blkdevs[i]->bd_name, name) == 0) {
                        bd = blkdevs[i];
                        break;
                }
        }
        mutex_unlock(&blkdev_lock);
        return bd;
}

static int
blkdev_overlaps(const struct blkdev *a, const struct blkdev *b)
{
        if (a == b || a->bd_parent == b || b->bd_parent == a)
                return 1;
        if (a->bd_parent == NULL || a->bd_parent != b->bd_parent)
                return 0;
        if (a->bd_start < b->bd_start)
                return b->bd_start - a->bd_start < a->bd_nsectors;
        return a->bd_start - b->bd_start < b->bd_nsectors;
}

int
blkdev_claim(struct blkdev *bd, enum blkdev_claim claim)
{
        int error = 0;

        if (claim <= BLKDEV_UNCLAIMED || claim > BLKDEV_RAW_WRITE)
                return EINVAL;
        mutex_lock(&blkdev_lock);
        for (int i = 0; i < nblkdevs; i++) {
                const struct blkdev *other = blkdevs[i];

                if (!blkdev_overlaps(bd, other))
                        continue;
                if ((other->bd_claim != BLKDEV_UNCLAIMED &&
                        (claim != BLKDEV_RAW_READ || other->bd_claim == BLKDEV_EXCLUSIVE)) ||
                    (claim == BLKDEV_EXCLUSIVE && other->bd_raw_readers != 0)) {
                        error = EBUSY;
                        break;
                }
        }
        if (error == 0) {
                if (claim == BLKDEV_RAW_READ)
                        bd->bd_raw_readers++;
                else
                        bd->bd_claim = claim;
        }
        mutex_unlock(&blkdev_lock);
        return error;
}

void
blkdev_unclaim(struct blkdev *bd, enum blkdev_claim claim)
{
        mutex_lock(&blkdev_lock);
        if (claim == BLKDEV_RAW_READ) {
                if (bd->bd_raw_readers == 0)
                        panic("blkdev_unclaim: no reader on %s", bd->bd_name);
                bd->bd_raw_readers--;
        } else {
                if (bd->bd_claim != claim || claim == BLKDEV_UNCLAIMED)
                        panic("blkdev_unclaim: wrong claim on %s", bd->bd_name);
                bd->bd_claim = BLKDEV_UNCLAIMED;
        }
        mutex_unlock(&blkdev_lock);
}

static int
blkdev_check(const struct blkdev *bd, uint64_t sector, size_t nsec)
{
        if (nsec == 0)
                return 0;
        if (sector >= bd->bd_nsectors || nsec > bd->bd_nsectors - sector)
                return ENXIO;
        return 0;
}

/* --- Transfers. --- */

/* Start a transfer within disk bd's limits, by its driver. */
static void
blkdev_start(struct blkdev *bd, struct buf *bp)
{
        size_t nsec;

        if (bd->bd_ops->bo_strategy != NULL) {
                bd->bd_ops->bo_strategy(bd, bp);
                return;
        }
        nsec = bp->b_bcount / bd->bd_secsize;
        bp->b_error = (bp->b_ioflags & BIO_READ) != 0 ?
            bd->bd_ops->bo_read(bd, (uint64_t)bp->b_blkno, bp->b_data, nsec) :
            bd->bd_ops->bo_write(bd, (uint64_t)bp->b_blkno, bp->b_data, nsec);
        biodone(bp);
}

void
blkdev_strategy(struct buf *bp)
{
        struct blkdev *bd = bp->b_dev;
        uint64_t sector = (uint64_t)bp->b_blkno;
        int read = (bp->b_ioflags & BIO_READ) != 0;
        size_t ss = bd->bd_secsize, maxio, off, n;
        int error = 0;

        bp->b_ioflags &= ~(uint32_t)BIO_DONE;
        bp->b_error = 0;
        bp->b_resid = 0;
        if (bp->b_bcount % ss != 0)
                error = EINVAL;
        else
                error = blkdev_check(bd, sector, bp->b_bcount / ss);
        /* A partition's sectors are its disk's, from where it starts. */
        while (error == 0 && bd->bd_parent != NULL) {
                if (!read && bd->bd_readonly)
                        error = EROFS;
                sector += bd->bd_start;
                bd = bd->bd_parent;
        }
        if (error == 0 && !read && bd->bd_readonly)
                error = EROFS;
        if (error != 0 || bp->b_bcount == 0) {
                bp->b_error = error;
                biodone(bp);
                return;
        }
        maxio = read ? blkdev_read_maxio(bd) : bd->bd_maxio;
        maxio -= maxio % ss;
        if (bd == bp->b_dev && bp->b_bcount <= maxio) {
                blkdev_start(bd, bp);
                return;
        }
        /*
         * Pieces of the disk's limit, all started before any is waited
         * for; the count holds one extra until the last is started.
         */
        bp->b_pending = 1;
        for (off = 0; off < bp->b_bcount; off += n) {
                struct buf *cb = getrbuf(KM_SLEEP);

                n = bp->b_bcount - off < maxio ? bp->b_bcount - off : maxio;
                cb->b_dev = bd;
                cb->b_blkno = (daddr_t)(sector + off / ss);
                cb->b_data = (char *)bp->b_data + off;
                cb->b_bcount = n;
                cb->b_ioflags = (bp->b_ioflags & BIO_READ) | BIO_PIECE;
                cb->b_parent = bp;
                (void)atomic_add_32_nv(&bp->b_pending, 1);
                blkdev_start(bd, cb);
        }
        bio_piecedone(bp);
}

/* A transfer waited for, traced as one. */
static int
blkdev_rw(struct blkdev *bd, uint64_t sector, void *buf, size_t nsec,
    int read)
{
        struct buf b;
        int error;

        if (nsec > bd->bd_nsectors)
                return ENXIO;
        bioinit(&b);
        b.b_dev = bd;
        b.b_blkno = (daddr_t)sector;
        b.b_data = buf;
        b.b_bcount = nsec * bd->bd_secsize;
        b.b_ioflags = read ? BIO_READ : 0;
        if (tr_active)
                tr_disk(0, bd, sector, nsec, read ? 0 : TRK_WRITE);
        blkdev_strategy(&b);
        error = biowait(&b);
        if (tr_active)
                tr_disk(1, bd, sector, nsec, read ? 0 : TRK_WRITE);
        return error;
}

int
blkdev_read(struct blkdev *bd, uint64_t sector, void *buf, size_t nsec)
{
        return blkdev_rw(bd, sector, buf, nsec, 1);
}

int
blkdev_write(struct blkdev *bd, uint64_t sector, const void *buf, size_t nsec)
{
        return blkdev_rw(bd, sector, (void *)(uintptr_t)buf, nsec, 0);
}

int
blkdev_flush(struct blkdev *bd)
{
        return bd->bd_ops->bo_flush != NULL ? bd->bd_ops->bo_flush(bd) : EOPNOTSUPP;
}

/* The i'th device registered, or NULL: devfs's block nodes. */
struct blkdev *
blkdev_index(int i)
{
        struct blkdev *bd = NULL;

        if (!blkdev_ready || i < 0)
                return NULL;
        mutex_lock(&blkdev_lock);
        if (i < nblkdevs)
                bd = blkdevs[i];
        mutex_unlock(&blkdev_lock);
        return bd;
}

/* Whether to lose this completion (blkdev_lose), counting it down. */
int
blkdev_lose_one(void)
{
        uint32_t n;

        while ((n = atomic_load_32(&blkdev_lose)) != 0)
                if (atomic_cas_32(&blkdev_lose, n, n - 1) == n)
                        return 1;
        return 0;
}

/* Whether to send this transfer past the end (blkdev_badlba), likewise. */
int
blkdev_badlba_one(void)
{
        uint32_t n;

        while ((n = atomic_load_32(&blkdev_badlba)) != 0)
                if (atomic_cas_32(&blkdev_badlba, n, n - 1) == n)
                        return 1;
        return 0;
}
