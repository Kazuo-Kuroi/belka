/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * Anonymous memory. See <vm/anon.h>.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/swap.h>
#include <sys/synch.h>
#include <sys/systm.h>

#include <machine/atomic.h>
#include <machine/param.h>

#include <vm/anon.h>
#include <vm/hat.h>
#include <vm/page.h>
#include <vm/pageout.h>

static struct kmem_zone *anon_zone;
static struct kmem_zone *amap_zone;
static volatile uint64_t anon_npages;
static volatile uint64_t anon_nswapped;

#define ANON_NLOCKS     64
static struct mutex anon_locks[ANON_NLOCKS];

static struct mutex *
anon_mutex(const struct anon *ap)
{
        return &anon_locks[((uintptr_t)ap / sizeof(*ap)) % ANON_NLOCKS];
}

void
anon_init(void)
{
        anon_zone = kmem_zone_init(sizeof(struct anon), "anon");
        amap_zone = kmem_zone_init(sizeof(struct anon_map), "anon_map");
        for (int i = 0; i < ANON_NLOCKS; i++)
                mutex_init(&anon_locks[i], "anon");
}

void
anon_lock(struct anon *ap)
{
        mutex_lock(anon_mutex(ap));
}

void
anon_unlock(struct anon *ap)
{
        mutex_unlock(anon_mutex(ap));
}

/* The page names ap, for the pager; ap's lock held, or ap still private. */
static void
page_own(struct page *pp, struct anon *ap)
{
        pp->p_private = ap;
        membar_producer();              /* the anon before the flag */
        atomic_or_32(&pp->p_mflags, PM_ANON);
}

static void
page_disown(struct page *pp)
{
        atomic_and_32(&pp->p_mflags, ~(uint32_t)PM_ANON);
        pp->p_private = NULL;
}

static struct anon *
anon_new(struct page *pp)
{
        struct anon *ap = kmem_zone_alloc(anon_zone, KM_SLEEP);

        ap->an_ref = 1;
        ap->an_slot = 0;
        ap->an_page = pp;
        atomic_add_64(&anon_npages, 1);
        return ap;
}

/*
 * A new anon holding a zeroed page, or NULL if memory is short. Its
 * page is the caller's to map, then publish.
 */
struct anon *
anon_zero(void)
{
        struct page *pp = page_alloc_user(PA_ZERO);

        return pp != NULL ? anon_new(pp) : NULL;
}

/* A new anon holding a copy of src (which stays in), or NULL. */
struct anon *
anon_copy(const struct page *src)
{
        struct page *pp = page_alloc_user(0);

        if (pp == NULL)
                return NULL;
        memcpy(page_to_kva(pp), page_to_kva(src), PAGESIZE);
        return anon_new(pp);
}

/*
 * A new anon's page, now mapped, given to the pager. Until then the
 * pager does not see it, so the caller needs no anon lock for it.
 */
void
anon_publish(struct anon *ap)
{
        page_own(ap->an_page, ap);
}

/*
 * Bring ap's page in if it is out: 0, ENOMEM if no page can be had
 * now, or the disk's error. ap's lock is held. The slot is freed once
 * the page is read: the page is newer than swap from then on.
 */
int
anon_getpage(struct anon *ap)
{
        struct page *pp;
        int error;

        if (ap->an_page != NULL)
                return 0;
        if ((pp = page_alloc_user(0)) == NULL)
                return ENOMEM;
        if ((error = swap_read(ap->an_slot, pp)) != 0) {
                page_free(pp, 0);
                return error;
        }
        swap_free(ap->an_slot);
        ap->an_slot = 0;
        ap->an_page = pp;
        atomic_add_64(&anon_nswapped, -1);
        page_own(pp, ap);
        return 0;
}

void
anon_rele(struct anon *ap)
{
        struct page *pp;

        if (atomic_dec_32_nv(&ap->an_ref) != 0)
                return;
        /* The pager may have the anon: wait for it to let go. */
        anon_lock(ap);
        if ((pp = ap->an_page) != NULL) {
                page_disown(pp);
                page_free(pp, 0);
        }
        if (ap->an_slot != 0) {
                swap_free(ap->an_slot);
                atomic_add_64(&anon_nswapped, -1);
        }
        anon_unlock(ap);
        kmem_zone_free(anon_zone, ap);
        atomic_add_64(&anon_npages, -1);
}

/*
 * The pager's: write pp, an anon's page, out to swap and free it. 1 if
 * it was, 0 if it is not one to take now (not an anon's, its anon or
 * one of its hats busy, a soft-locked address space, an I/O error), -1
 * if swap is full. The page's anon is trusted only once its lock is
 * held: freeing an anon disowns its page under that lock first.
 */
int
anon_pageout(struct page *pp)
{
        struct anon *ap;
        swapslot_t slot;

        if ((pp->p_mflags & PM_ANON) == 0)
                return 0;
        membar_consumer();
        if ((ap = pp->p_private) == NULL || !mutex_trylock(anon_mutex(ap)))
                return 0;
        if ((pp->p_mflags & PM_ANON) == 0 || pp->p_private != ap ||
            ap->an_page != pp || hat_pageunload(pp, NULL, NULL) != 0) {
                anon_unlock(ap);
                return 0;
        }
        if ((slot = swap_alloc()) == 0) {
                anon_unlock(ap);
                return -1;
        }
        if (swap_write(slot, pp) != 0) {
                swap_free(slot);
                anon_unlock(ap);
                return 0;
        }
        swap_set_owner(slot, ap);
        ap->an_slot = slot;
        ap->an_page = NULL;
        page_disown(pp);
        atomic_add_64(&anon_nswapped, 1);
        anon_unlock(ap);
        page_free(pp, 0);
        return 1;
}

uint64_t
anon_pages(void)
{
        return anon_npages;
}

/* Anons whose page is out on swap. */
uint64_t
anon_swapped(void)
{
        return anon_nswapped;
}

/* A map of npages empty slots. */
struct anon_map *
amap_alloc(size_t npages)
{
        struct anon_map *amp = kmem_zone_alloc(amap_zone, KM_SLEEP);

        mutex_init(&amp->am_lock, "anon_map");
        amp->am_ref = 1;
        amp->am_npages = npages;
        amp->am_slot = npages != 0 ?
            kmem_zalloc(npages * sizeof(struct anon *), KM_SLEEP) : NULL;
        return amp;
}

void
amap_hold(struct anon_map *amp)
{
        (void)atomic_inc_32_nv(&amp->am_ref);
}

void
amap_rele(struct anon_map *amp)
{
        if (atomic_dec_32_nv(&amp->am_ref) != 0)
                return;
        amap_free_range(amp, 0, amp->am_npages);
        if (amp->am_slot != NULL)
                kmem_free(amp->am_slot, amp->am_npages * sizeof(struct anon *));
        kmem_zone_free(amap_zone, amp);
}

/* Give the map at least npages slots. am_lock is held. */
int
amap_grow(struct anon_map *amp, size_t npages)
{
        struct anon **slot;

        if (npages <= amp->am_npages)
                return 0;
        slot = kmem_zalloc(npages * sizeof(*slot), KM_SLEEP);
        if (amp->am_slot != NULL) {
                memcpy(slot, amp->am_slot, amp->am_npages * sizeof(*slot));
                kmem_free(amp->am_slot, amp->am_npages * sizeof(*slot));
        }
        amp->am_slot = slot;
        amp->am_npages = npages;
        return 0;
}

/*
 * A new map of npages slots sharing, by reference, the anons of slots
 * [start, start + npages) of amp: the copy fork makes of a private
 * segment.
 */
struct anon_map *
amap_copy(struct anon_map *amp, size_t start, size_t npages)
{
        struct anon_map *nmp = amap_alloc(npages);

        mutex_lock(&amp->am_lock);
        for (size_t i = 0; i < npages && start + i < amp->am_npages; i++) {
                struct anon *ap = amp->am_slot[start + i];

                if (ap != NULL) {
                        (void)atomic_inc_32_nv(&ap->an_ref);
                        nmp->am_slot[i] = ap;
                }
        }
        mutex_unlock(&amp->am_lock);
        return nmp;
}

/* Release the anons of slots [start, start + npages). */
void
amap_free_range(struct anon_map *amp, size_t start, size_t npages)
{
        mutex_lock(&amp->am_lock);
        for (size_t i = start; i < start + npages && i < amp->am_npages;
            i++) {
                if (amp->am_slot[i] != NULL) {
                        anon_rele(amp->am_slot[i]);
                        amp->am_slot[i] = NULL;
                }
        }
        mutex_unlock(&amp->am_lock);
}

/*
 * Bring in the page of the anon swap says owns slot (swap -d): 0 (also
 * if it is no longer so), ENOMEM, or the disk's error. ap is trusted
 * only with its lock held and swap still naming it the owner: freeing
 * an anon frees its slot, and so clears the owner, under that lock.
 */
int
anon_swapin(struct anon *ap, uint32_t slot)
{
        int error = 0;

        anon_lock(ap);
        if (swap_owner_is(slot, ap) && ap->an_page == NULL &&
            ap->an_slot == slot)
                error = anon_getpage(ap);
        anon_unlock(ap);
        return error;
}
