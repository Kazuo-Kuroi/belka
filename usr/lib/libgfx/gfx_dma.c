/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * libgfx: DMA memory for the device, contiguous or scattered, mapped by
 * the driver, each page's device address known, and shared by
 * descriptor.
 */

#define _XOPEN_SOURCE 700

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gfx.h"

struct gfx_dma *
gfx_dma_alloc(struct gfx_dev *gd, size_t size, uint64_t limit, int flags)
{
        struct gfx_dma *dm = calloc(1, sizeof(*dm));
        struct pci_iodma io;
        struct pci_iopages pp;
        void *va;
        int e;

        if (dm == NULL)
                return NULL;
        memset(&io, 0, sizeof(io));
        io.pd_size = size;
        io.pd_limit = limit;
        io.pd_flags = (flags & GFX_DMA_SG) != 0 ? PCI_DMA_SG : 0;
        if (ioctl(gd->gd_fd, PCIIOC_DMAALLOC, &io) != 0)
                goto fail;
        dm->gdm_id = io.pd_id;
        dm->gdm_size = (size_t)io.pd_size;
        dm->gdm_dva = io.pd_dva;
        dm->gdm_npages = dm->gdm_size / 4096;
        if ((dm->gdm_pages = calloc(dm->gdm_npages, sizeof(uint64_t))) ==
            NULL)
                goto unalloc;
        memset(&pp, 0, sizeof(pp));
        pp.pp_id = io.pd_id;
        pp.pp_count = (uint32_t)dm->gdm_npages;
        pp.pp_addrs = (uint64_t)(uintptr_t)dm->gdm_pages;
        if (ioctl(gd->gd_fd, PCIIOC_DMAPAGES, &pp) != 0)
                goto unalloc;
        va = mmap(NULL, dm->gdm_size, PROT_READ | PROT_WRITE, MAP_SHARED,
            gd->gd_fd, (off_t)PCI_MAP_DMA(io.pd_id));
        if (va == MAP_FAILED)
                goto unalloc;
        dm->gdm_va = va;
        return dm;

unalloc:
        e = errno;
        (void)ioctl(gd->gd_fd, PCIIOC_DMAFREE, &io.pd_id);
        errno = e;
fail:
        e = errno;
        free(dm->gdm_pages);
        free(dm);
        errno = e;
        return NULL;
}

void
gfx_dma_free(struct gfx_dev *gd, struct gfx_dma *dm)
{
        uint32_t id = dm->gdm_id;

        (void)munmap((void *)(uintptr_t)dm->gdm_va, dm->gdm_size);
        (void)ioctl(gd->gd_fd, PCIIOC_DMAFREE, &id);
        free(dm->gdm_pages);
        free(dm);
}

int
gfx_dma_export(struct gfx_dev *gd, const struct gfx_dma *dm)
{
        struct pci_ioexport pe;

        memset(&pe, 0, sizeof(pe));
        pe.pe_id = dm->gdm_id;
        if (ioctl(gd->gd_fd, PCIIOC_DMAEXPORT, &pe) != 0)
                return -1;
        return pe.pe_fd;
}

int
gfx_dma_usage(struct gfx_dev *gd, uint64_t *pinned, uint64_t *limit)
{
        struct pci_ioinfo pi;

        if (ioctl(gd->gd_fd, PCIIOC_INFO, &pi) != 0)
                return -1;
        *pinned = pi.pi_pinned;
        *limit = pi.pi_pinlimit;
        return 0;
}
