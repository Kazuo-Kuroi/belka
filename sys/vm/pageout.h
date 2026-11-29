/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * The pager (vm/vm_pageout.c): when the memory free or cached falls
 * below lotsfree, its thread writes anonymous pages out to swap until
 * it is back above. A fault that could not get a page waits for it
 * (page_wait).
 */

#ifndef _VM_PAGEOUT_H_
#define _VM_PAGEOUT_H_

#include <stddef.h>
#include <stdint.h>

struct pageout_stats {
        size_t          po_lotsfree;    /* the pager starts below this */
        size_t          po_minfree;
        uint64_t        po_scans;       /* passes */
        uint64_t        po_scanned;     /* pages looked at */
        uint64_t        po_out;         /* pages written out */
        uint64_t        po_full;        /* passes stopped by full swap */
};

void pageout_init(void);
int page_wait(void);
struct page;
struct page *page_alloc_user(int);
int pageout_self(void);
void pageout_get_stats(struct pageout_stats *);
/* The self-tests': one pass, now, as if memory were short. */
size_t pageout_scan(size_t);

#endif /* _VM_PAGEOUT_H_ */
