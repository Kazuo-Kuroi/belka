/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * The pager. See <vm/pageout.h>.
 *
 * A clock: the hand goes round the managed pages (page_scan), and an
 * anon's page whose translations have not been used since the hand last
 * passed (hat_pagesync clears their accessed bits) is written to swap
 * and freed (anon_pageout); one that has been used is passed over this
 * time. A pass goes on until lotsfree is reached, or the hand has been
 * round twice, or swap is full.
 *
 * File pages are not the pager's: a mapping holds its page, and a page
 * nobody holds is on the cache list already, where the allocator takes
 * it when it needs one. Nor are the pages of an address space that read
 * or write has soft-locked (hat_softlock).
 *
 * The thread runs when a fault waits for memory and, ten times a
 * second, when memory is below lotsfree. Waiters sleep until the pass
 * after their request is over; one that freed nothing, with nothing
 * free, tells them there is no memory.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/errno.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/swap.h>
#include <sys/synch.h>
#include <sys/systm.h>

#include <machine/atomic.h>

#include <vm/anon.h>
#include <vm/hat.h>
#include <vm/page.h>
#include <vm/pageout.h>

#define PO_TICK         (HZ / 10)

static struct mutex po_lock;
static struct sv po_done;               /* a pass is over */
static struct sema po_sema;             /* the thread's work */
static uint64_t po_gen;                 /* passes over, under po_lock */
static int po_freed_last;               /* the last pass freed some */
static size_t po_hand;                  /* the clock's, the thread's */
static volatile uint32_t po_kicked;
static struct pageout_stats po_st;
static struct kthread *po_thread;

/*
 * One pass, of at most limit pages looked at (0: twice round). The
 * thread's, or a self-test's with the thread idle. The pages freed.
 */
size_t
pageout_scan(size_t limit)
{
        size_t managed = page_managed(), freed = 0, looked = 0;

        if (limit == 0)
                limit = 2 * managed;
        po_st.po_scans++;
        while (looked < limit && page_freemem() < po_st.po_lotsfree) {
                struct page *pp = page_scan(&po_hand);
                int r;

                if (pp == NULL)
                        break;
                looked++;
                if ((pp->p_mflags & PM_ANON) == 0 || hat_pagesync(pp))
                        continue;
                if ((r = anon_pageout(pp)) < 0) {
                        po_st.po_full++;
                        break;
                }
                freed += (size_t)r;
        }
        po_st.po_scanned += looked;
        po_st.po_out += freed;
        return freed;
}

static void
pageout_tick(void *arg __unused)
{
        if (swap_configured() && page_freemem() < po_st.po_lotsfree &&
            atomic_swap_32(&po_kicked, 1) == 0)
                vsema(&po_sema);
        (void)timeout(pageout_tick, NULL, PO_TICK);
}

static void
pageout_thread(void *arg __unused)
{
        for (;;) {
                size_t freed = 0;

                psema(&po_sema);
                atomic_swap_32(&po_kicked, 0);
                if (swap_configured())
                        freed = pageout_scan(0);
                mutex_lock(&po_lock);
                po_freed_last = freed != 0;
                po_gen++;
                sv_broadcast(&po_done);
                mutex_unlock(&po_lock);
        }
}

void
pageout_init(void)
{
        size_t managed = page_managed();

        mutex_init(&po_lock, "pageout");
        sv_init(&po_done, "pageout");
        sema_init(&po_sema, 0, "pageout");
        /* A sixty-fourth of memory, between 1 MB and 256 MB. */
        po_st.po_lotsfree = managed / 64;
        if (po_st.po_lotsfree < btop(1024 * 1024))
                po_st.po_lotsfree = btop(1024 * 1024);
        if (po_st.po_lotsfree > btop(256 * 1024 * 1024))
                po_st.po_lotsfree = btop(256 * 1024 * 1024);
        po_st.po_minfree = po_st.po_lotsfree / 4;
        po_thread = kthread_create(pageout_thread, NULL, PRI_KERNEL - 5,
            "pageout");
        (void)timeout(pageout_tick, NULL, PO_TICK);
}

/*
 * A fault found no page: wait for the pager's next pass. 0 to try
 * again, ENOMEM if there is no swap, or the pass freed nothing and
 * what is free is the kernel's reserve.
 */
int
page_wait(void)
{
        uint64_t gen;

        if (!swap_configured())
                return ENOMEM;
        mutex_lock(&po_lock);
        gen = po_gen;
        if (atomic_swap_32(&po_kicked, 1) == 0)
                vsema(&po_sema);
        while (po_gen == gen) {
                sv_wait_mutex(&po_done, &po_lock);      /* and lets it go */
                mutex_lock(&po_lock);
        }
        if (!po_freed_last && page_freemem() < po_st.po_minfree) {
                mutex_unlock(&po_lock);
                return ENOMEM;
        }
        mutex_unlock(&po_lock);
        return 0;
}

void
pageout_get_stats(struct pageout_stats *st)
{
        *st = po_st;
}

/*
 * A page for a user's fault, or NULL to wait for the pager: with swap
 * there, the last minfree pages are kept for the kernel (whose own
 * allocations cannot wait) and for the pager's I/O.
 */
struct page *
page_alloc_user(int flags)
{
        if (swap_configured() && page_freemem() < po_st.po_minfree)
                return NULL;
        return page_alloc(0, flags);
}

/* Whether this is the pager's thread, which must never wait for itself. */
int
pageout_self(void)
{
        return po_thread != NULL && curthread == po_thread;
}
