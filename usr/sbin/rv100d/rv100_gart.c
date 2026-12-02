/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/* The PCI GART maps one GPU aperture to pinned, IOMMU-mapped memory. */

#include <errno.h>

#include "rv100.h"

#define PCI_STATUS_REG  0x06
#define PCI_STATUS_CAPS (1u << 4)
#define PCI_CAP_PTR     0x34
#define PCI_CAP_AGP_ID  0x02

/* Conventional PCI only. An AGP board needs its bridge's aperture. */
static int
rv_gart_pci(struct rv100 *r)
{
        int64_t status = gfx_cfg_read(r->r_gd, PCI_STATUS_REG, 2);
        int64_t next;

        if (status < 0)
                return -1;
        if ((status & PCI_STATUS_CAPS) == 0)
                return 0;
        next = gfx_cfg_read(r->r_gd, PCI_CAP_PTR, 1);
        for (int i = 0; i < 48 && next > 0; i++) {
                int64_t cap;

                if (next < 0x40 || next > 0xfc || (next & 3) != 0)
                        break;
                cap = gfx_cfg_read(r->r_gd, (unsigned int)next, 2);
                if (cap < 0)
                        return -1;
                if ((cap & 0xff) == PCI_CAP_AGP_ID) {
                        errno = ENOTSUP;
                        return -1;
                }
                next = cap >> 8;
        }
        if (next == 0)
                return 0;
        if (next > 0)
                errno = EIO;
        return -1;
}

/* Each entry is an aligned, little-endian PCI address, with no flags. */
int
rv_gart_prepare(struct rv100 *r)
{
        struct rv_gart *g = &r->r_gart;
        const size_t pages = RV_GART_SIZE / RV_GART_PAGE;
        const int flags = GFX_DMA_SG | GFX_DMA_IOVA;

        if (g->rg_table != NULL)
                return 0;
        g->rg_table = gfx_dma_alloc(r->r_gd, pages * 4, UINT32_MAX, flags);
        if (g->rg_table == NULL)
                return -1;
        g->rg_store = gfx_dma_alloc(r->r_gd, RV_GART_SIZE, UINT32_MAX, flags);
        if (g->rg_store == NULL) {
                int error = errno;

                (void)rv_gart_fini(r);
                errno = error;
                return -1;
        }
        for (size_t i = 0; i < pages; i++) {
                volatile uint8_t *entry = g->rg_table->gdm_va + i * 4;
                uint64_t addr = g->rg_store->gdm_pages[i];

                if (addr > UINT32_MAX || (addr & (RV_GART_PAGE - 1)) != 0) {
                        (void)rv_gart_fini(r);
                        errno = EOVERFLOW;
                        return -1;
                }
                for (unsigned int b = 0; b < 4; b++)
                        entry[b] = (uint8_t)(addr >> (8 * b));
        }
        gfx_wc_flush();
        return 0;
}

/* Fit an aligned GPU aperture outside the memory controller's VRAM range. */
static int
rv_gart_aperture(struct rv100 *r, uint32_t *base)
{
        uint32_t fb = rv_rd(r, RV_MC_FB_LOCATION);
        uint64_t end = ((uint64_t)(fb >> 16) + 1) << 16;
        uint64_t candidate = (end + RV_GART_SIZE - 1) &
            ~(uint64_t)(RV_GART_SIZE - 1);

        if (end < (uint64_t)r->r_fbbase + r->r_vram) {
                errno = ENOTSUP;
                return -1;
        }
        if (candidate + RV_GART_SIZE > (UINT64_C(1) << 32)) {
                if (r->r_fbbase < RV_GART_SIZE) {
                        errno = ENOSPC;
                        return -1;
                }
                candidate = (r->r_fbbase - RV_GART_SIZE) & ~(RV_GART_SIZE - 1);
        }
        *base = (uint32_t)candidate;
        return 0;
}

int
rv_gart_enable(struct rv100 *r)
{
        struct rv_gart *g = &r->r_gart;
        uint32_t ctl, table, last;

        if (g->rg_active)
                return 0;
        if (rv_gart_pci(r) != 0 || rv_gart_aperture(r, &g->rg_base) != 0 ||
            rv_2d_idle(r) != 0)
                return -1;
        ctl = rv_rd(r, RV_AIC_CNTL);
        if ((ctl & RV_AIC_TRANSLATE) != 0) {
                errno = EBUSY;
                return -1;
        }
        if (rv_gart_prepare(r) != 0)
                return -1;
        g->rg_ctl = ctl;
        g->rg_lo = rv_rd(r, RV_AIC_LO_ADDR);
        g->rg_hi = rv_rd(r, RV_AIC_HI_ADDR);
        g->rg_pt = rv_rd(r, RV_AIC_PT_BASE);
        g->rg_active = 1;

        table = (uint32_t)g->rg_table->gdm_dva;
        last = g->rg_base + RV_GART_SIZE - 1;
        rv_wr(r, RV_AIC_CNTL, ctl | RV_AIC_DIS_OUTSIDE);
        rv_wr(r, RV_AIC_LO_ADDR, g->rg_base);
        rv_wr(r, RV_AIC_HI_ADDR, last);
        rv_wr(r, RV_AIC_PT_BASE, table);
        rv_wr(r, RV_AIC_CNTL, ctl | RV_AIC_DIS_OUTSIDE | RV_AIC_TRANSLATE);
        if ((rv_rd(r, RV_AIC_CNTL) & RV_AIC_TRANSLATE) == 0 ||
            rv_rd(r, RV_AIC_LO_ADDR) != g->rg_base ||
            (rv_rd(r, RV_AIC_HI_ADDR) | (RV_GART_PAGE - 1)) != last ||
            rv_rd(r, RV_AIC_PT_BASE) != table) {
                (void)rv_gart_fini(r);
                errno = ENOTSUP;
                return -1;
        }
        return 0;
}

int
rv_gart_fini(struct rv100 *r)
{
        struct rv_gart *g = &r->r_gart;

        if (g->rg_active) {
                /* On failure, closing the claim blocks DMA before freeing. */
                if (rv_2d_idle(r) != 0)
                        return -1;
                rv_wr(r, RV_AIC_CNTL, g->rg_ctl | RV_AIC_DIS_OUTSIDE);
                if ((rv_rd(r, RV_AIC_CNTL) & RV_AIC_TRANSLATE) != 0) {
                        errno = EIO;
                        return -1;
                }
                rv_wr(r, RV_AIC_PT_BASE, g->rg_pt);
                rv_wr(r, RV_AIC_HI_ADDR, g->rg_hi);
                rv_wr(r, RV_AIC_LO_ADDR, g->rg_lo);
                rv_wr(r, RV_AIC_CNTL, g->rg_ctl);
                (void)rv_rd(r, RV_AIC_CNTL);
                g->rg_active = 0;
        }
        if (g->rg_store != NULL) {
                gfx_dma_free(r->r_gd, g->rg_store);
                g->rg_store = NULL;
        }
        if (g->rg_table != NULL) {
                gfx_dma_free(r->r_gd, g->rg_table);
                g->rg_table = NULL;
        }
        return 0;
}
