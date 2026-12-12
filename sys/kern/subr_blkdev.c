/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * Block device registry and range-checked I/O. See <sys/blkdev.h>.
 * Requests larger than a device's read or write limit are split.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/blkdev.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/trace.h>

#include <machine/atomic.h>

static struct blkdev *blkdevs[BLKDEV_MAX];
static int nblkdevs;
static struct mutex blkdev_lock;
static int blkdev_ready;

/*
 * The registry and the partition scan's lock, before any driver can
 * register a disk (a USB controller's thread among them).
 */
void
blkdev_init(void)
{
        mutex_init(&blkdev_lock, "blkdev");
        blkdev_gpt_init();
        blkdev_ready = 1;
}

long blkdev_timeout = 30 * HZ;
volatile uint32_t blkdev_lose;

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

int
blkdev_read(struct blkdev *bd, uint64_t sector, void *buf, size_t nsec)
{
        size_t per = blkdev_read_maxio(bd) / bd->bd_secsize;
        int error = blkdev_check(bd, sector, nsec);

        while (error == 0 && nsec > 0) {
                size_t n = nsec < per ? nsec : per;

                if (tr_active)
                        tr_disk(0, bd, sector, n, 0);
                error = bd->bd_ops->bo_read(bd, sector, buf, n);
                if (tr_active)
                        tr_disk(1, bd, sector, n, 0);
                sector += n;
                buf = (char *)buf + n * bd->bd_secsize;
                nsec -= n;
        }
        return error;
}

int
blkdev_write(struct blkdev *bd, uint64_t sector, const void *buf, size_t nsec)
{
        size_t per = bd->bd_maxio / bd->bd_secsize;
        int error = blkdev_check(bd, sector, nsec);

        if (error == 0 && bd->bd_readonly)
                error = EROFS;
        while (error == 0 && nsec > 0) {
                size_t n = nsec < per ? nsec : per;

                if (tr_active)
                        tr_disk(0, bd, sector, n, TRK_WRITE);
                error = bd->bd_ops->bo_write(bd, sector, buf, n);
                if (tr_active)
                        tr_disk(1, bd, sector, n, TRK_WRITE);
                sector += n;
                buf = (const char *)buf + n * bd->bd_secsize;
                nsec -= n;
        }
        return error;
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
