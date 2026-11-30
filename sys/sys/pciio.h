/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-30
 * SPDX-License-Identifier: MIT
 */

/*
 * PCI device handles (dev/pci/pci_user.c): a PCI function given to a
 * privileged process to drive from user mode, its DMA kept to what it
 * was given by the IOMMU.
 *
 * /dev/pci/B:DD.F is function F of device DD on bus B. Anyone the mode
 * lets (the superuser) may open it to look (PCIIOC_INFO,
 * PCIIOC_CFGREAD). Opening it for writing claims it: one claim at a
 * time, and only of a function no kernel driver has. The claim's file
 * then:
 *
 *   - maps a BAR (mmap at PCI_MAP_BAR(n)), uncached;
 *   - enables it (PCIIOC_ENABLE: memory decoding and bus mastering;
 *     bus mastering only if the IOMMU remaps it, so that its DMA can
 *     reach nothing it was not given);
 *   - allocates DMA memory (PCIIOC_DMAALLOC): physically contiguous,
 *     below a limit the device can address, given to the device at its
 *     physical address (pd_dva), and mapped by the claimant at
 *     PCI_MAP_DMA(id);
 *   - takes its interrupt (PCIIOC_IRQ: MSI): read() then returns the
 *     interrupts since the last read, as a uint64_t, waiting for one.
 *
 * The claim ends when its file is closed, or when the superuser revokes
 * it (PCIIOC_REVOKE, through any open of the node): bus mastering and
 * decoding are turned off, the interrupt is let go, every mapping of the
 * BARs and of the DMA memory is taken from every process that has one (a
 * touch afterwards is a fault), the function is reset if it can be
 * (function-level reset), and the DMA memory is taken from the device
 * and freed. A revoked claim's file answers EIO.
 *
 * This header is shared with user programs and uses no kernel types.
 */

#ifndef _SYS_PCIIO_H_
#define _SYS_PCIIO_H_

#include <stdint.h>

#define PCI_NBARS_IO    6

struct pci_iobar {
        uint64_t        pb_addr;        /* 0 if not implemented */
        uint64_t        pb_size;
        uint32_t        pb_flags;       /* PCI_IOBAR_* */
        uint32_t        pb_pad;
};
#define PCI_IOBAR_IO      0x01            /* I/O space: not mappable */
#define PCI_IOBAR_64      0x02
#define PCI_IOBAR_PREFETCH 0x04

struct pci_ioinfo {
        uint16_t        pi_vendor, pi_device;
        uint16_t        pi_subvendor, pi_subdevice;
        uint8_t         pi_bus, pi_dev, pi_fn, pi_class;
        uint8_t         pi_subclass, pi_progif, pi_revision, pi_pad;
        uint32_t        pi_flags;       /* PCI_INFO_* */
        uint32_t        pi_msix;        /* MSI-X vectors, or 0 */
        struct pci_iobar pi_bar[PCI_NBARS_IO];
        char            pi_driver[16];  /* the kernel's driver, or "" */
};
#define PCI_INFO_CLAIMED 0x01
#define PCI_INFO_REMAPPED 0x02          /* its DMA goes through the IOMMU */
#define PCI_INFO_MSI    0x04

struct pci_iocfg {
        uint32_t        pc_reg;         /* byte offset */
        uint32_t        pc_width;       /* 1, 2 or 4 */
        uint32_t        pc_value;
        uint32_t        pc_pad;
};

struct pci_iodma {
        uint64_t        pd_size;        /* in: bytes (rounded to pages) */
        uint64_t        pd_limit;       /* in: the highest address it may
                                           have; 0 for any */
        uint64_t        pd_dva;         /* out: the device's address */
        uint32_t        pd_id;          /* out: for PCI_MAP_DMA, DMAFREE */
        uint32_t        pd_pad;
};

#define PCIIOC          ('P' << 8)
#define PCIIOC_INFO     (PCIIOC | 1)    /* struct pci_ioinfo */
#define PCIIOC_CFGREAD  (PCIIOC | 2)    /* struct pci_iocfg */
#define PCIIOC_ENABLE   (PCIIOC | 3)
#define PCIIOC_DMAALLOC (PCIIOC | 4)    /* struct pci_iodma */
#define PCIIOC_DMAFREE  (PCIIOC | 5)    /* uint32_t: the id */
#define PCIIOC_IRQ      (PCIIOC | 6)    /* MSI, read() for its count */
#define PCIIOC_REVOKE   (PCIIOC | 7)    /* the superuser ends the claim */

/* mmap offsets: a BAR, or a DMA allocation, from its start. */
#define PCI_MAP_SHIFT   40
#define PCI_MAP_BAR(n)  ((uint64_t)(n) << PCI_MAP_SHIFT)
#define PCI_MAP_DMA(id) ((uint64_t)(8 + (id)) << PCI_MAP_SHIFT)

#endif /* _SYS_PCIIO_H_ */
