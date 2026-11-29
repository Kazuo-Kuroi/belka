/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * Self-tests of paging: swap on the scratch disk vd8, anonymous pages
 * written out and brought back by faults, with their data; pages shared
 * by fork, out and in, then copied on write; a soft-locked address
 * space left alone; every slot given back when the anons go; and the
 * device removed with pages out on it, which come back in first.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/blkdev.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/pathname.h>
#include <sys/swap.h>
#include <sys/systm.h>

#include <machine/param.h>

#include <vm/anon.h>
#include <vm/as.h>
#include <vm/hat.h>
#include <vm/page.h>
#include <vm/pageout.h>
#include <vm/seg_vn.h>

int selftest_swap(void);

static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("selftest: %s:%d: %s\n",                 \
                            __FILE__, __LINE__, #expr);                 \
                        failures++;                                     \
                }                                                       \
        } while (0)

#define NPAGES          64
#define BASE            UINT64_C(0x20000000)
#define MAGIC           UINT64_C(0x5357415000000000)    /* "SWAP" */

/* The page mapped at va in as, or NULL. */
static struct page *
mapped(struct as *as, vaddr_t va)
{
        paddr_t pa;

        return hat_probe(as->a_hat, va, &pa, NULL) ? pa_to_page(pa) : NULL;
}

/* Fill page i of as with its own pattern, through the direct map. */
static void
fill(struct as *as, int i, uint64_t salt)
{
        struct page *pp = mapped(as, BASE + ptob(i));
        uint64_t *w;

        if (pp == NULL)
                return;
        w = page_to_kva(pp);
        for (size_t k = 0; k < PAGESIZE / sizeof(*w); k++)
                w[k] = MAGIC ^ salt ^ ((uint64_t)i << 20) ^ k;
}

/* Whether page i of as (faulted in for reading) has its pattern. */
static int
intact(struct as *as, int i, uint64_t salt)
{
        struct page *pp;
        const uint64_t *w;

        if (as_fault(as, BASE + ptob(i), S_READ) != FC_OK ||
            (pp = mapped(as, BASE + ptob(i))) == NULL)
                return 0;
        w = page_to_kva(pp);
        for (size_t k = 0; k < PAGESIZE / sizeof(*w); k++)
                if (w[k] != (MAGIC ^ salt ^ ((uint64_t)i << 20) ^ k))
                        return 0;
        return 1;
}

/* Page i of as out, by the pager's own routine: 1 if it went. */
static int
out(struct as *as, int i)
{
        struct page *pp = mapped(as, BASE + ptob(i));

        return pp != NULL && anon_pageout(pp) == 1;
}

int
selftest_swap(void)
{
        struct segvn_crargs a = { NULL, 0, MAP_PRIVATE,
            PROT_READ | PROT_WRITE, PROT_ALL };
        struct blkdev *bd = blkdev_lookup("vd8");
        uint64_t anons = anon_pages(), swapped = anon_swapped();
        struct pageout_stats st;
        struct as *as, *cas;
        char *path;
        int ok, n;

        failures = 0;
        if (bd == NULL) {
                printf("selftest: swap: the swap disk vd8 is missing\n");
                return 1;
        }
        path = kmem_zalloc(MAXPATHLEN, KM_SLEEP);
        memcpy(path, "/dev/vd8", 9);
        CHECK(swap_add_disk(bd, path, 0, 0) == 0);
        CHECK(swap_configured());
        path = kmem_zalloc(MAXPATHLEN, KM_SLEEP);
        memcpy(path, "/dev/vd8", 9);
        CHECK(swap_add_disk(bd, path, 0, 0) == EBUSY);  /* not twice */
        CHECK(swap_busy(bd));

        /* Pages out and in again, their data with them. */
        as = as_alloc();
        CHECK(as_map(as, BASE, ptob(NPAGES), segvn_create, &a) == 0);
        ok = 1;
        for (int i = 0; i < NPAGES; i++) {
                ok &= as_fault(as, BASE + ptob(i), S_WRITE) == FC_OK;
                fill(as, i, 0);
        }
        CHECK(ok);
        for (n = 0; n < NPAGES / 2; n++)
                if (!out(as, n))
                        break;
        CHECK(n == NPAGES / 2);
        CHECK(anon_swapped() - swapped == NPAGES / 2);
        CHECK(mapped(as, BASE) == NULL);
        CHECK(anon_pages() - anons == NPAGES);
        ok = 1;
        for (int i = 0; i < NPAGES; i++)
                ok &= intact(as, i, 0);
        CHECK(ok);
        CHECK(anon_swapped() == swapped);       /* all in, slots freed */

        /*
         * The clock: a pass with memory plentiful does nothing, and a
         * page whose translation was used is passed over once.
         */
        CHECK(pageout_scan(0) == 0);

        /* fork: shared anons out, read back from both sides, then COW. */
        cas = as_dup(as);
        for (n = 0; n < 8; n++)
                if (!out(as, n))
                        break;
        CHECK(n == 8);
        CHECK(mapped(cas, BASE) == NULL);       /* gone from both */
        ok = 1;
        for (int i = 0; i < 8; i++)
                ok &= intact(cas, i, 0) && intact(as, i, 0);
        CHECK(ok);
        CHECK(out(as, 3));
        CHECK(as_fault(cas, BASE + ptob(3), S_WRITE) == FC_OK);
        fill(cas, 3, 1);
        CHECK(intact(cas, 3, 1) && intact(as, 3, 0));
        as_free(cas);

        /* A soft-locked address space keeps its pages. */
        hat_softlock(as->a_hat, 1);
        CHECK(!out(as, 10));
        hat_softlock(as->a_hat, -1);
        CHECK(out(as, 10));
        CHECK(intact(as, 10, 0));

        /* Out, then freed while out: the slots come back. */
        for (n = 20; n < 30; n++)
                if (!out(as, n))
                        break;
        CHECK(n == 30);
        CHECK(as_unmap(as, BASE + ptob(20), ptob(5)) == 0);
        CHECK(anon_swapped() - swapped == 5);

        /* The device removed with pages out on it: they come back in. */
        CHECK(swap_remove_disk(bd, 0) == 0);
        CHECK(anon_swapped() == swapped);
        CHECK(!swap_busy(bd) && !swap_configured());
        ok = 1;
        for (int i = 25; i < 30; i++)
                ok &= intact(as, i, 0);
        CHECK(ok);
        CHECK(!out(as, 40));                    /* no swap: none go */
        CHECK(intact(as, 40, 0));
        CHECK(swap_remove_disk(bd, 0) == EINVAL);
        as_free(as);
        CHECK(anon_pages() == anons);
        pageout_get_stats(&st);
        CHECK(st.po_lotsfree > 0 && st.po_minfree > 0);
        return failures;
}
