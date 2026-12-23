/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * The vnode segment driver: mappings of files and anonymous memory,
 * after System V seg_vn.
 *
 * A segment maps pages of a vnode, or nothing (anonymous, zero-filled),
 * shared or private. Pages a private segment writes, and every page of
 * an anonymous one, are anons in the segment's anon map. Page-cache
 * pages are mapped directly while nobody writes them, each mapping
 * holding the page.
 *
 * Shared writable mappings of files are written back by the file
 * system's VOP_PUTPAGE (msync, the flusher), and tmpfs's pages are its
 * storage (decisions, 2026-12-07 and 2026-12-15).
 */

#ifndef _VM_SEG_VN_H_
#define _VM_SEG_VN_H_

#include <stddef.h>
#include <stdint.h>

#include <sys/types.h>

#include <machine/types.h>

struct anon_map;
struct seg;
struct vnode;

struct segvn_crargs {
        struct vnode    *vp;            /* NULL: anonymous */
        off_t           offset;         /* in vp of the first page */
        int             type;           /* MAP_SHARED or MAP_PRIVATE */
        unsigned int    prot;
        unsigned int    maxprot;
};

struct segvn_data {
        struct vnode    *svd_vp;
        off_t           svd_offset;
        int             svd_type;
        unsigned int    svd_prot;
        unsigned int    svd_maxprot;
        struct anon_map *svd_amp;
        size_t          svd_anon_index; /* slot of the first page */
        void            *svd_shm;       /* a System V segment, or NULL */
        vaddr_t         svd_shmbase;    /* where it was attached */
        unsigned int    svd_flags;      /* SVD_* */
};

/*
 * svd_flags. A locked segment (mlock) has all its pages faulted in and
 * maps each with HAT_LOCK, which keeps the pager off it; fork's copy is
 * not locked.
 */
#define SVD_LOCKED      0x0001

/* segvn_create_shm's arguments: a shared memory segment's attach. */
struct segvn_shmargs {
        struct anon_map *amp;           /* the segment's pages */
        void            *shm;           /* held for this attach already */
        unsigned int    prot;
        unsigned int    maxprot;
};

int segvn_create(struct seg *, void *);
int segvn_extend(struct seg *, size_t);
struct vnode *segvn_shared_vnode(struct seg *);
int segvn_shared_key(struct seg *, vaddr_t, const void **, uint64_t *);
int segvn_create_shm(struct seg *, void *);
int segvn_shm_info(struct seg *, void **, vaddr_t *);
int segvn_map_info(struct seg *, unsigned int *, int *, struct vnode **,
    off_t *);
int segvn_core_info(struct seg *, unsigned int *, int *);
int segvn_core_page(struct seg *, vaddr_t);

#endif /* _VM_SEG_VN_H_ */
