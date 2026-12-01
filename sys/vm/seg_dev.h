/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-30
 * SPDX-License-Identifier: MIT
 */

/*
 * The device segment driver: a range of physical memory (a device's
 * registers, or memory given to it) mapped into a user address space,
 * shared, and taken back on demand.
 *
 * Each mapping belongs to a devmap, the owner's record of all of them:
 * devmap_revoke() unloads every one, in every address space, and from
 * then on a touch is a fault (FC_NOMAP). The devmap is held by its owner
 * and by each segment, so it outlives both.
 *
 * Locking: dm_lock, a mutex, covers the devmap's list, its revoked flag,
 * and each of its segments' ranges. A fault takes it (under a_lock) from
 * the check until the page is loaded, so that a revocation and a fault
 * never cross.
 */

#ifndef _VM_SEG_DEV_H_
#define _VM_SEG_DEV_H_

#include <stdint.h>

#include <sys/synch.h>

#include <machine/types.h>

struct seg;
struct segdev_data;

struct devmap {
        struct mutex    dm_lock;
        volatile uint32_t dm_ref;
        int             dm_revoked;
        struct segdev_data *dm_segs;
        /*
         * A scattered object: its pages' addresses, the segments' pa
         * then being an offset into it. Set before the first mapping;
         * the owner frees the list only once the map is revoked.
         */
        const paddr_t   *dm_pages;
        size_t          dm_npages;
};

struct segdev_crargs {
        struct devmap   *dm;
        paddr_t         pa;             /* the first page (or its offset) */
        unsigned int    prot;           /* PROT_* */
        unsigned int    attr;           /* HAT_NOCACHE for registers */
};

struct devmap *devmap_alloc(void);
void devmap_hold(struct devmap *);
void devmap_rele(struct devmap *);
void devmap_revoke(struct devmap *);
int segdev_create(struct seg *, void *);

#endif /* _VM_SEG_DEV_H_ */
