/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-30
 * SPDX-License-Identifier: MIT
 */

/* The device segment driver. See <vm/seg_dev.h>. */

#include <stddef.h>
#include <stdint.h>

#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/mman.h>
#include <sys/synch.h>
#include <sys/systm.h>

#include <machine/atomic.h>
#include <machine/param.h>

#include <vm/as.h>
#include <vm/hat.h>
#include <vm/seg.h>
#include <vm/seg_dev.h>

struct segdev_data {
        struct devmap   *sd_dm;
        paddr_t         sd_pa;          /* of s_base */
        unsigned int    sd_prot;
        unsigned int    sd_attr;
        struct seg      *sd_seg;
        struct segdev_data *sd_next;    /* dm_segs */
};

static int segdev_dup(struct seg *, struct seg *);
static int segdev_unmap(struct seg *, vaddr_t, size_t);
static void segdev_free(struct seg *);
static int segdev_fault(struct seg *, vaddr_t, enum seg_rw);
static int segdev_setprot(struct seg *, unsigned int);
static int segdev_split(struct seg *, vaddr_t);
static int segdev_lock(struct seg *, int);

static const struct seg_ops segdev_ops = {
        segdev_dup, segdev_unmap, segdev_free, segdev_fault, segdev_setprot,
        segdev_split, segdev_lock
};

/* A device's memory is never paged: there is nothing to lock. */
static int
segdev_lock(struct seg *seg __unused, int op __unused)
{
        return 0;
}

struct devmap *
devmap_alloc(void)
{
        struct devmap *dm = kmem_zalloc(sizeof(*dm), KM_SLEEP);

        mutex_init(&dm->dm_lock, "devmap");
        dm->dm_ref = 1;
        return dm;
}

void
devmap_hold(struct devmap *dm)
{
        (void)atomic_inc_32_nv(&dm->dm_ref);
}

void
devmap_rele(struct devmap *dm)
{
        if (atomic_dec_32_nv(&dm->dm_ref) == 0)
                kmem_free(dm, sizeof(*dm));
}

/* Every mapping unloaded, and none made again. */
void
devmap_revoke(struct devmap *dm)
{
        mutex_lock(&dm->dm_lock);
        dm->dm_revoked = 1;
        for (struct segdev_data *sd = dm->dm_segs; sd != NULL;
            sd = sd->sd_next)
                hat_unload(sd->sd_seg->s_as->a_hat, sd->sd_seg->s_base,
                    btop(sd->sd_seg->s_size), NULL, NULL);
        mutex_unlock(&dm->dm_lock);
}

static unsigned int
hat_attr(const struct segdev_data *sd)
{
        return sd->sd_attr | ((sd->sd_prot & PROT_WRITE) != 0 ? HAT_WRITE :
            0) | ((sd->sd_prot & PROT_EXEC) != 0 ? HAT_EXEC : 0);
}

/* A new segment's data, on dm's list. dm_lock held. */
static struct segdev_data *
sd_new(struct devmap *dm, struct seg *seg, paddr_t pa, unsigned int prot,
    unsigned int attr)
{
        struct segdev_data *sd = kmem_zalloc(sizeof(*sd), KM_SLEEP);

        sd->sd_dm = dm;
        sd->sd_pa = pa;
        sd->sd_prot = prot;
        sd->sd_attr = attr;
        sd->sd_seg = seg;
        sd->sd_next = dm->dm_segs;
        dm->dm_segs = sd;
        devmap_hold(dm);
        seg->s_ops = &segdev_ops;
        seg->s_data = sd;
        return sd;
}

int
segdev_create(struct seg *seg, void *argsp)
{
        const struct segdev_crargs *a = argsp;
        int error = 0;

        mutex_lock(&a->dm->dm_lock);
        if (a->dm->dm_revoked)
                error = ENXIO;
        else
                (void)sd_new(a->dm, seg, a->pa, a->prot, a->attr);
        mutex_unlock(&a->dm->dm_lock);
        return error;
}

static int
segdev_dup(struct seg *seg, struct seg *nseg)
{
        struct segdev_data *sd = seg->s_data;

        mutex_lock(&sd->sd_dm->dm_lock);
        (void)sd_new(sd->sd_dm, nseg, sd->sd_pa, sd->sd_prot, sd->sd_attr);
        mutex_unlock(&sd->sd_dm->dm_lock);
        return 0;
}

static int
segdev_split(struct seg *seg, vaddr_t addr)
{
        struct segdev_data *sd = seg->s_data;
        size_t off = addr - seg->s_base;
        struct seg *nseg;

        if (off == 0 || off >= seg->s_size || (off & PAGEOFFSET) != 0)
                return EINVAL;
        nseg = seg_alloc(seg->s_as, addr, seg->s_size - off);
        mutex_lock(&sd->sd_dm->dm_lock);
        (void)sd_new(sd->sd_dm, nseg, sd->sd_pa + off, sd->sd_prot,
            sd->sd_attr);
        seg->s_size = off;
        mutex_unlock(&sd->sd_dm->dm_lock);
        return 0;
}

static int
segdev_unmap(struct seg *seg, vaddr_t addr, size_t len)
{
        struct segdev_data *sd = seg->s_data;
        vaddr_t end = seg->s_base + seg->s_size;
        int error;

        hat_unload(seg->s_as->a_hat, addr, btop(len), NULL, NULL);
        if (addr == seg->s_base || addr + len == end) {
                mutex_lock(&sd->sd_dm->dm_lock);
                if (addr == seg->s_base) {
                        seg->s_base += len;
                        sd->sd_pa += len;
                }
                seg->s_size -= len;
                mutex_unlock(&sd->sd_dm->dm_lock);
                return 0;
        }
        if ((error = segdev_split(seg, addr)) != 0)
                return error;
        return segdev_unmap(seg->s_next, addr, len);
}

static void
segdev_free(struct seg *seg)
{
        struct segdev_data *sd = seg->s_data, **sdp;
        struct devmap *dm = sd->sd_dm;

        hat_unload(seg->s_as->a_hat, seg->s_base, btop(seg->s_size), NULL,
            NULL);
        mutex_lock(&dm->dm_lock);
        for (sdp = &dm->dm_segs; *sdp != NULL; sdp = &(*sdp)->sd_next)
                if (*sdp == sd) {
                        *sdp = sd->sd_next;
                        break;
                }
        mutex_unlock(&dm->dm_lock);
        kmem_free(sd, sizeof(*sd));
        devmap_rele(dm);
}

static int
segdev_fault(struct seg *seg, vaddr_t va, enum seg_rw rw)
{
        struct segdev_data *sd = seg->s_data;
        unsigned int need = rw == S_WRITE ? PROT_WRITE :
            rw == S_EXEC ? PROT_EXEC : PROT_READ;
        int fc = FC_OK, r;

        /* Device memory is never a debugger's to write (S_OTHER). */
        if (rw == S_OTHER || (sd->sd_prot & need) == 0)
                return FC_PROT;
        mutex_lock(&sd->sd_dm->dm_lock);
        if (sd->sd_dm->dm_revoked) {
                fc = FC_NOMAP;
        } else {
                paddr_t pa = sd->sd_pa + (ptrunc(va) - seg->s_base);

                /* A scattered object: pa is the offset of the page. */
                if (sd->sd_dm->dm_pages != NULL) {
                        size_t i = (size_t)(pa / PAGESIZE);

                        if (i >= sd->sd_dm->dm_npages) {
                                mutex_unlock(&sd->sd_dm->dm_lock);
                                return FC_NOMAP;
                        }
                        pa = sd->sd_dm->dm_pages[i];
                }
                r = hat_memload(seg->s_as->a_hat, ptrunc(va), pa,
                    hat_attr(sd));
                fc = r == 0 || r == -1 ? FC_OK : FC_NOMEM;
        }
        mutex_unlock(&sd->sd_dm->dm_lock);
        return fc;
}

static int
segdev_setprot(struct seg *seg, unsigned int prot)
{
        struct segdev_data *sd = seg->s_data;

        sd->sd_prot = prot;
        hat_unload(seg->s_as->a_hat, seg->s_base, btop(seg->s_size), NULL,
            NULL);
        return 0;
}
