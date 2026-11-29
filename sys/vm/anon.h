/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * Anonymous memory: pages with no file behind them, after the System V
 * anon layer.
 *
 * An anon is one page of anonymous data with a reference count. An
 * anon map is an array of anons, one slot per page of a private or
 * anonymous segment. fork copies a private segment's map by taking
 * another reference on each anon; a write to an anon with more than one
 * reference copies it (copy on write).
 *
 * An anon's data is in its page (an_page) or, once the pager has
 * written it out, on swap (an_slot), and is brought back by the next
 * fault (anon_getpage), which frees the slot: a page that is in has no
 * copy on swap. A resident page names its anon (p_private, PM_ANON),
 * from when it is published (anon_publish), once it is mapped, so that
 * the pager can find the anon from the page.
 *
 * Locking: am_lock (a mutex) protects a map's slots. Anon reference
 * counts are atomic, since one anon may be shared by the maps of
 * several processes. Each anon has a lock, one of a hashed set of
 * mutexes (anon_lock), which covers its page and its slot: a fault
 * holds it from finding the page until the page is mapped, and the
 * pager from taking the mappings away until the page is freed. It is
 * taken after am_lock; the pager, which holds no map, only tries it.
 */

#ifndef _VM_ANON_H_
#define _VM_ANON_H_

#include <stddef.h>
#include <stdint.h>

#include <sys/synch.h>

struct page;

struct anon {
        volatile uint32_t an_ref;
        uint32_t        an_slot;        /* its swap slot, or 0 */
        struct page     *an_page;       /* NULL while it is out */
};

struct anon_map {
        struct mutex    am_lock;
        volatile uint32_t am_ref;
        size_t          am_npages;
        struct anon     **am_slot;
};

void anon_init(void);
struct anon *anon_zero(void);
struct anon *anon_copy(const struct page *);
void anon_publish(struct anon *);
void anon_lock(struct anon *);
void anon_unlock(struct anon *);
int anon_getpage(struct anon *);
void anon_rele(struct anon *);
int anon_pageout(struct page *);
int anon_swapin(struct anon *, uint32_t);
struct anon_map *amap_alloc(size_t);
void amap_hold(struct anon_map *);
void amap_rele(struct anon_map *);
int amap_grow(struct anon_map *, size_t);
struct anon_map *amap_copy(struct anon_map *, size_t, size_t);
void amap_free_range(struct anon_map *, size_t, size_t);
uint64_t anon_pages(void);
uint64_t anon_swapped(void);

#endif /* _VM_ANON_H_ */
