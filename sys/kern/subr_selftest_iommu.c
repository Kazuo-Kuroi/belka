/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * Self-tests of DMA remapping, when the machine has an IOMMU (QEMU's
 * intel-iommu): loading and unloading, two loads of one page, and a
 * device told to write where it was not given leaving the page as it
 * was, with the fault recorded; then the same write, loaded, landing.
 * The first NVMe controller is the device. Without an IOMMU, skipped.
 *
 * Then, with QEMU's edu device: its DMA blocked (pci_dma_block) while
 * the page stays loaded, and let through again; its MSI delivered
 * through its remapping entry, and, with interrupt remapping, its
 * messages forged in the old format and naming another source's entry,
 * both refused and seen as faults.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/intr.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/systm.h>

#include <machine/param.h>

#include <vm/hat.h>
#include <vm/kva.h>
#include <vm/page.h>

#include "dev/pci/pcireg.h"
#include "dev/pci/pcivar.h"

int selftest_iommu(void);
int nvme_selftest_identify(struct pci_dev *, paddr_t);

static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("selftest: %s:%d: %s\n",                 \
                            __FILE__, __LINE__, #expr);                 \
                        failures++;                                     \
                }                                                       \
        } while (0)

static struct pci_dev *
first_nvme(void)
{
        for (unsigned int i = 0; i < pci_ndevices(); i++) {
                struct pci_dev *pd = pci_device(i);

                if (pd->pd_class == 0x01 && pd->pd_subclass == 0x08 &&
                    pd->pd_softc != NULL)
                        return pd;
        }
        return NULL;
}

static int
untouched(const uint8_t *p)
{
        for (size_t i = 0; i < PAGESIZE; i++)
                if (p[i] != 0xa5)
                        return 0;
        return 1;
}

/* --- QEMU's edu device. --- */

#define EDU_IRQRAISE    0x60
#define EDU_IRQACK      0x64
#define EDU_DMASRC      0x80
#define EDU_DMADST      0x88
#define EDU_DMACNT      0x90
#define EDU_DMACMD      0x98
#define EDU_BUF         0x40000         /* its own memory */
#define EDU_DMA_FROMDEV 2               /* else to it */
#define EDU_REACH       ((paddr_t)1 << 28)

static volatile uint8_t *edu;
static volatile int edu_irqs;

static struct pci_dev *
find_edu(void)
{
        for (unsigned int i = 0; i < pci_ndevices(); i++) {
                struct pci_dev *pd = pci_device(i);

                if (pd->pd_vendor == 0x1234 && pd->pd_device == 0x11e8 &&
                    pd->pd_driver == NULL && pd->pd_user == NULL)
                        return pd;
        }
        return NULL;
}

static void
edu_w64(unsigned int off, uint64_t v)
{
        *(volatile uint64_t *)(volatile void *)(edu + off) = v;
}

/* One page by its DMA engine: 0, or -1 if it did not finish. */
static int
edu_dma(paddr_t src, paddr_t dst, int fromdev)
{
        edu_w64(EDU_DMASRC, src);
        edu_w64(EDU_DMADST, dst);
        edu_w64(EDU_DMACNT, PAGESIZE);
        edu_w64(EDU_DMACMD, (uint64_t)(fromdev ? EDU_DMA_FROMDEV : 0) | 1);
        for (int i = 0; i < 200; i++) {
                if ((*(volatile uint64_t *)(volatile void *)
                    (edu + EDU_DMACMD) & 1) == 0)
                        return 0;
                delay(1);
        }
        return -1;
}

static int
edu_intr(void *arg __unused)
{
        edu_irqs++;
        return 1;
}

/* Raise its interrupt: whether its handler ran within half a second. */
static int
edu_raise(void)
{
        int before = edu_irqs;

        *(volatile uint32_t *)(volatile void *)(edu + EDU_IRQRAISE) = 1;
        for (int i = 0; i < HZ / 2 && edu_irqs == before; i++)
                delay(1);
        *(volatile uint32_t *)(volatile void *)(edu + EDU_IRQACK) = 1;
        return edu_irqs != before;
}

static void
selftest_edu(void)
{
        struct pci_dev *pd = find_edu();
        struct page *pa, *pb;
        uint8_t *a, *b;
        uint64_t faults;
        void *ih;
        int cap;

        if (pd == NULL || !pci_dma_remapped(pd)) {
                printf("selftest: iommu: no remapped edu device; skipped\n");
                return;
        }
        pa = page_alloc_below(0, PA_ZERO, EDU_REACH - 1);
        pb = page_alloc_below(0, PA_ZERO, EDU_REACH - 1);
        edu = pci_map_bar(pd, 0, 0, PAGESIZE);
        CHECK(pa != NULL && pb != NULL && edu != NULL);
        if (pa == NULL || pb == NULL || edu == NULL)
                goto out;
        a = page_to_kva(pa);
        b = page_to_kva(pb);
        for (size_t i = 0; i < PAGESIZE; i++)
                a[i] = (uint8_t)(i * 13 + 1);
        memset(b, 0xa5, PAGESIZE);
        CHECK(pci_dma_load(pd, page_to_pa(pa), PAGESIZE) == 0);
        CHECK(pci_dma_load(pd, page_to_pa(pb), PAGESIZE) == 0);
        pci_enable(pd, 0);

        /* Its DMA blocked, the page still loaded: stopped and seen. */
        CHECK(edu_dma(page_to_pa(pa), EDU_BUF, 0) == 0);
        pci_dma_block(pd, 1);
        faults = pci_dma_faults();
        CHECK(edu_dma(EDU_BUF, page_to_pa(pb), 1) == 0);
        CHECK(untouched(b));
        CHECK(pci_dma_faults() > faults);
        pci_dma_block(pd, 0);
        CHECK(edu_dma(EDU_BUF, page_to_pa(pb), 1) == 0);
        CHECK(memcmp(a, b, PAGESIZE) == 0);

        /* Its own message. */
        edu_irqs = 0;
        ih = pci_msi_establish(pd, 0, edu_intr, NULL, "edutest");
        CHECK(ih != NULL);
        if (ih != NULL) {
                CHECK(edu_raise());
                if (pci_intr_remapped(pd)) {
                        /*
                         * Forged: the old format, at its own vector,
                         * where the unit is known to block it.
                         */
                        faults = pci_dma_faults();
                        if (pci_md_selftest_msi_forge(pd, 0) == 0) {
                                CHECK(!edu_raise());
                                CHECK(pci_dma_faults() > faults);
                        }
                        /* Forged: another source's entry. */
                        faults = pci_dma_faults();
                        CHECK(pci_md_selftest_msi_forge(pd, 1) == 0);
                        CHECK(!edu_raise());
                        CHECK(pci_dma_faults() > faults);
                }
                intr_disestablish(ih);
        }
        if ((cap = pci_find_cap(pd, PCI_CAP_MSI, 0)) != 0)
                pci_conf_write(pd, cap + PCI_MSI_CTL, 2,
                    pci_conf_read(pd, cap + PCI_MSI_CTL, 2) &
                    ~(uint32_t)PCI_MSI_CTL_ENABLE);
        pci_conf_write(pd, PCI_COMMAND_STATUS_REG, 2,
            pci_conf_read(pd, PCI_COMMAND_STATUS_REG, 2) &
            ~(uint32_t)(PCI_COMMAND_MEM | PCI_COMMAND_MASTER));
        pci_dma_unload(pd, page_to_pa(pa), PAGESIZE);
        pci_dma_unload(pd, page_to_pa(pb), PAGESIZE);
        printf("selftest: iommu: edu's DMA blocked and let through; its "
            "interrupt %s\n", pci_intr_remapped(pd) ? "remapped, forgeries "
            "refused" : "delivered (not remapped)");
out:
        if (edu != NULL)
                kva_unmap_phys((void *)(uintptr_t)edu, PAGESIZE);
        edu = NULL;
        if (pa != NULL)
                page_free(pa, 0);
        if (pb != NULL)
                page_free(pb, 0);
}

int
selftest_iommu(void)
{
        struct pci_dev *pd = first_nvme();
        struct page *pg;
        uint8_t *va;
        paddr_t pa;
        uint64_t faults;
        int st;

        failures = 0;
        selftest_edu();
        if (pd == NULL || !pci_dma_remapped(pd)) {
                printf("selftest: iommu: no remapped NVMe controller; "
                    "skipped\n");
                return failures;
        }
        if ((pg = page_alloc(0, 0)) == NULL)
                return 1;
        va = page_to_kva(pg);
        pa = page_to_pa(pg);

        /* Loads and unloads, counted per page. */
        CHECK(!pci_dma_loaded(pd, pa));
        CHECK(pci_dma_load(pd, pa + 16, 32) == 0);
        CHECK(pci_dma_load(pd, pa + 2048, 32) == 0);    /* the same page */
        CHECK(pci_dma_loaded(pd, pa));
        pci_dma_unload(pd, pa + 16, 32);
        CHECK(pci_dma_loaded(pd, pa));
        pci_dma_unload(pd, pa + 2048, 32);
        CHECK(!pci_dma_loaded(pd, pa));

        /* A page list: one load and one unload for all of them. */
        {
                paddr_t list[2] = { pa + 100, pa };     /* the same page */

                CHECK(pci_dma_load_pages(pd, list, 2) == 0);
                CHECK(pci_dma_loaded(pd, pa));
                pci_dma_unload_pages(pd, list, 1);
                CHECK(pci_dma_loaded(pd, pa));
                pci_dma_unload_pages(pd, list + 1, 1);
                CHECK(!pci_dma_loaded(pd, pa));
        }

        /* Not given: the write is stopped, and the fault seen. */
        memset(va, 0xa5, PAGESIZE);
        faults = pci_dma_faults();
        /* (QEMU's controller answers success even so: the page tells.) */
        (void)nvme_selftest_identify(pd, pa);
        CHECK(untouched(va));
        CHECK(pci_dma_faults() > faults);

        /* Given: it lands (the controller's vendor ID first). */
        CHECK(pci_dma_load(pd, pa, PAGESIZE) == 0);
        st = nvme_selftest_identify(pd, pa);
        pci_dma_unload(pd, pa, PAGESIZE);
        CHECK(st == 0);
        CHECK(va[0] == (uint8_t)pd->pd_vendor &&
            va[1] == (uint8_t)(pd->pd_vendor >> 8));
        page_free(pg, 0);
        printf("selftest: iommu: a stray write stopped and seen, a loaded "
            "one landed\n");
        return failures;
}
