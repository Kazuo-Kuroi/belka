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
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/systm.h>

#include <machine/param.h>

#include <vm/page.h>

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
        if (pd == NULL || !pci_dma_remapped(pd)) {
                printf("selftest: iommu: no remapped NVMe controller; "
                    "skipped\n");
                return 0;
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
