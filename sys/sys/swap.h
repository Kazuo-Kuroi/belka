/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * swapctl(cmd, arg), System V's, which is uadmin(A_SWAPCTL, cmd, arg):
 *
 *   SC_ADD      arg is a swapres: swap on the disk sr_name, from block
 *               sr_start for sr_length blocks (512 bytes each; 0 for the
 *               rest of the disk). The superuser only.
 *   SC_REMOVE   arg is a swapres naming one added: no more of it. EBUSY
 *               while pages are out on it.
 *   SC_GETNSWP  how many there are (the return value).
 *   SC_LIST     arg is a swaptable with swt_n entries, each ste_path
 *               pointing at MAXPATHLEN bytes: they are filled, and the
 *               number filled is returned.
 *   SC_GETUSAGE arg is a swapusage: pages allocated, in use, and there.
 *
 * The numbers are System V's.
 */

#ifndef _SYS_SWAP_H_
#define _SYS_SWAP_H_

#include <stdint.h>

#include <sys/types.h>

#define SC_ADD          1
#define SC_LIST         2
#define SC_REMOVE       3
#define SC_GETNSWP      4
#define SC_GETUSAGE     5

/* ste_flags */
#define ST_INDEL        0x01            /* being removed */
#define ST_NOTREADY     0x02            /* being added */

typedef struct swapres {
        char            *sr_name;
        off_t           sr_start;       /* in 512-byte blocks */
        off_t           sr_length;
} swapres_t;

typedef struct swapent {
        char            *ste_path;
        off_t           ste_start;      /* in 512-byte blocks */
        off_t           ste_length;
        long            ste_pages;      /* pages it holds */
        long            ste_free;       /* of them, free */
        long            ste_flags;      /* ST_* */
} swapent_t;

typedef struct swaptable {
        int             swt_n;
        struct swapent  swt_ent[1];     /* swt_n of them */
} swaptbl_t;

typedef struct swapusage {
        unsigned long   stu_allocated;  /* pages out on swap */
        unsigned long   stu_used;       /* the same: none are reserved */
        unsigned long   stu_max;        /* pages there are */
} swapusage_t;

#ifdef _KERNEL
struct page;

/*
 * The kernel's side (vm/vm_swap.c). A slot names one page on one swap
 * device; 0 is none. The pager allocates and writes them, a fault reads
 * them back, and an anon frees its own.
 */
typedef uint32_t swapslot_t;

void swap_init(void);
int swapctl(int, void *, uint64_t *);
swapslot_t swap_alloc(void);
void swap_free(swapslot_t);
int swap_write(swapslot_t, struct page *);
int swap_read(swapslot_t, struct page *);
int swap_configured(void);
struct blkdev;
int swap_busy(const struct blkdev *);
int swap_add_disk(struct blkdev *, char *, off_t, off_t);
int swap_remove_disk(struct blkdev *, off_t);
struct anon;
void swap_set_owner(swapslot_t, struct anon *);
int swap_owner_is(swapslot_t, const struct anon *);
#endif

#endif /* _SYS_SWAP_H_ */
