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
 * PCIIOC_CFGREAD). Opening it for writing claims it, one claim at a
 * time. A function a kernel driver has is taken from it for the claim,
 * if the driver can let it go (virtio-net's can, while nothing has its
 * interface open or plumbed; others are EBUSY), and given back to it
 * when the claim ends. The claim's file then:
 *
 *   - maps a BAR (mmap at PCI_MAP_BAR(n)): uncached, or write-combining
 *     if prefetchable unless PCI_MAP_UC is or'd in;
 *   - enables it (PCIIOC_ENABLE: memory decoding and bus mastering;
 *     only if the IOMMU remaps both its DMA and its interrupts, so that
 *     it can reach no memory and raise no interrupt it was not given);
 *   - writes its configuration space (PCIIOC_CFGWRITE), except what the
 *     kernel keeps: the header, and the MSI, MSI-X and PCI Express
 *     capabilities, and ATS, PRI, PASID, SR-IOV and ACS;
 *   - allocates DMA memory (PCIIOC_DMAALLOC), pinned: within its cap
 *     (pi_pinlimit: a quarter of memory, for every claim together, or
 *     less if PCIIOC_PINLIMIT sets it), else ENOMEM; physically
 *     contiguous (up to 4 MB), or scattered pages (PCI_DMA_SG, up to
 *     256 MB, each one's address from PCIIOC_DMAPAGES, for the device's
 *     own page tables); normally the device sees their physical addresses.
 *     PCI_DMA_IOVA makes scattered pages contiguous in the IOMMU below
 *     the requested device address limit, regardless of their physical
 *     addresses. The claimant maps either kind as one range at
 *     PCI_MAP_DMA(id); PCIIOC_DMAEXPORT gives an allocation a descriptor of its own, to pass to other
 *     processes, which map it from offset 0 (MAP_SHARED) and lose the
 *     mapping when the claim ends;
 *   - takes its interrupts (PCIIOC_IRQ: up to pq_want MSI-X vectors,
 *     else its one MSI, else, or with PCI_IRQ_INTX, its line: masked at
 *     the function by each interrupt until PCIIOC_IRQUNMASK, once the
 *     claimant has cleared the cause): read() then returns, for each
 *     vector, the
 *     interrupts since the last read (a uint64_t each, as many as fit),
 *     waiting for one; poll() reports POLLIN when there are some. A
 *     vector with PCI_IRQ_STORM unread is masked until the next read,
 *     and counted in pi_storms;
 *   - lends the kernel console a display (PCIIOC_CONSOLE): a 32-bit
 *     framebuffer in one of its memory BARs, which the console draws on
 *     from then on in place of any other, and up to PCI_CONS_MAXSHOW
 *     register writes that put it on the screen, which the kernel makes
 *     when it panics (and at once, with PCI_CONS_SHOW). One claim at a
 *     time has it (else EBUSY); a width of 0 takes it back, as the end
 *     of the claim does, before the function is reset.
 *
 * The claim ends when its file is closed, when the superuser revokes
 * it (PCIIOC_REVOKE, through any open of the node), or after
 * PCI_FAULT_LIMIT IOMMU faults by the function (pi_faults), or when its
 * claimant's watchdog expires (PCIIOC_WATCHDOG sets a period in
 * milliseconds; PCIIOC_PET within each one keeps the claim): bus
 * mastering and decoding are turned off, its DMA blocked, its
 * interrupts let go, every mapping of the BARs and of the DMA memory
 * taken from every process that has one (a touch afterwards is a
 * fault), the function reset if it can be (pi_reset: a function-level
 * reset, else D3hot and back where that resets it, else a reset of its
 * secondary bus where it is alone there), and the DMA memory taken
 * from the device and freed. A revoked claim's file answers EIO, and
 * poll() POLLHUP.
 *
 * A claimant that has put the function back as it found it, its DMA
 * done, may ask that it be left running when its file is closed
 * (PCIIOC_KEEP), as a display driver does to leave the firmware's
 * picture on the screen. Only with its DMA remapped (else EPERM). Then
 * the close ends the claim as above, but leaves decoding and bus
 * mastering as they were at the open, does not block its DMA and does
 * not reset it; its DMA memory is taken from the IOMMU before it is
 * freed, so the function can reach only what it could before the
 * claim (a display's reserved memory). The kernel console takes back
 * a boot display in its BARs. A revoke, a watchdog or faults end the
 * claim as above whatever was asked.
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
        uint32_t        pi_faults;      /* IOMMU faults during the claim */
        uint32_t        pi_storms;      /* vectors masked for storms */
        uint32_t        pi_reset;       /* PCI_RESET_*: how it can be */
        uint32_t        pi_lastreset;   /* PCI_RESET_*: at the last end */
        uint64_t        pi_pinned;      /* DMA memory the claim has, bytes */
        uint64_t        pi_pinlimit;    /* and may have */
        struct pci_iobar pi_bar[PCI_NBARS_IO];
        char            pi_driver[16];  /* the kernel's driver, or "" */
};
#define PCI_INFO_CLAIMED 0x01
#define PCI_INFO_REMAPPED 0x02          /* its DMA goes through the IOMMU */
#define PCI_INFO_MSI    0x04
#define PCI_INFO_INTREMAP 0x08         /* its interrupts are remapped */

#define PCI_RESET_NONE  0
#define PCI_RESET_FLR   1               /* function-level reset */
#define PCI_RESET_PM    2               /* D3hot and back */
#define PCI_RESET_BUS   3               /* its secondary bus */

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
        uint32_t        pd_flags;       /* in: PCI_DMA_* */
};
#define PCI_DMA_SG      0x01            /* scattered pages (up to 256 MB) */
#define PCI_DMA_IOVA    0x02            /* with SG: contiguous device range
                                           below 4 GB, needs an IOMMU */

struct pci_iopages {
        uint32_t        pp_id;          /* in: the allocation */
        uint32_t        pp_count;       /* in: room; out: its pages */
        uint64_t        pp_addrs;       /* in: where (uint64_t each) */
};

struct pci_ioirq {
        uint32_t        pq_want;        /* in: vectors wanted */
        uint32_t        pq_got;         /* out: vectors given */
        uint32_t        pq_flags;       /* in, out: PCI_IRQ_* */
        uint32_t        pq_pad;
};
struct pci_ioexport {
        uint32_t        pe_id;          /* in: the DMA allocation */
        int32_t         pe_fd;          /* out: a descriptor for it */
        uint64_t        pe_size;        /* out: its size in bytes */
};

/* A register write: (what it reads & ~pr_mask) | (pr_value & pr_mask). */
struct pci_ioreg {
        uint32_t        pr_bar;         /* a memory BAR */
        uint32_t        pr_offset;      /* into it; 4-byte aligned */
        uint32_t        pr_value;
        uint32_t        pr_mask;        /* 0xffffffff: written whole */
};

#define PCI_CONS_MAXSHOW 8
#define PCI_CONS_SHOW   0x01            /* the writes, now, too */

/*
 * A display for the console: pc_width by pc_height pixels of 32 bits,
 * pc_pitch bytes apart, at pc_offset into memory BAR pc_bar; red,
 * green and blue 8 bits each, at those shifts.
 */
struct pci_iocons {
        uint32_t        pc_bar;
        uint32_t        pc_flags;       /* PCI_CONS_* */
        uint64_t        pc_offset;
        uint32_t        pc_width;       /* 0: the console taken back */
        uint32_t        pc_height;
        uint32_t        pc_pitch;
        uint8_t         pc_shift[3];    /* red, green, blue */
        uint8_t         pc_pad;
        uint32_t        pc_nshow;
        uint32_t        pc_pad2;
        struct pci_ioreg pc_show[PCI_CONS_MAXSHOW];
};

#define PCI_IRQ_MSIX    0x01            /* out: MSI-X (else MSI) */
#define PCI_IRQ_INTX    0x02            /* in: the line, please; out: it */
#define PCI_IRQ_MAXVEC  32
#define PCI_IRQ_STORM   1024            /* unread, and a vector is masked */
#define PCI_FAULT_LIMIT 8               /* IOMMU faults, and it is revoked */

#define PCIIOC          ('P' << 8)
#define PCIIOC_INFO     (PCIIOC | 1)    /* struct pci_ioinfo */
#define PCIIOC_CFGREAD  (PCIIOC | 2)    /* struct pci_iocfg */
#define PCIIOC_ENABLE   (PCIIOC | 3)
#define PCIIOC_DMAALLOC (PCIIOC | 4)    /* struct pci_iodma */
#define PCIIOC_DMAFREE  (PCIIOC | 5)    /* uint32_t: the id */
#define PCIIOC_IRQ      (PCIIOC | 6)    /* struct pci_ioirq */
#define PCIIOC_REVOKE   (PCIIOC | 7)    /* the superuser ends the claim */
#define PCIIOC_CFGWRITE (PCIIOC | 8)    /* struct pci_iocfg */
#define PCIIOC_WATCHDOG (PCIIOC | 9)    /* uint32_t: milliseconds, 0 off */
#define PCIIOC_PET      (PCIIOC | 10)   /* the claimant is alive */
#define PCIIOC_DMAEXPORT (PCIIOC | 11)  /* struct pci_ioexport */
#define PCIIOC_PINLIMIT (PCIIOC | 12)   /* uint64_t: bytes, 0 for the most */
#define PCIIOC_DMAPAGES (PCIIOC | 13)   /* struct pci_iopages */
#define PCIIOC_IRQUNMASK (PCIIOC | 14)  /* the line again, its cause cleared */
#define PCIIOC_CONSOLE  (PCIIOC | 15)   /* struct pci_iocons */
#define PCIIOC_KEEP     (PCIIOC | 16)   /* left running at the close */

/* mmap offsets: a BAR, or a DMA allocation, from its start. */
#define PCI_MAP_SHIFT   40
#define PCI_MAP_BAR(n)  ((uint64_t)(n) << PCI_MAP_SHIFT)
#define PCI_MAP_DMA(id) ((uint64_t)(8 + (id)) << PCI_MAP_SHIFT)
/* Or'd into a BAR's offset: uncached even if prefetchable (registers). */
#define PCI_MAP_UC      ((uint64_t)1 << (PCI_MAP_SHIFT - 1))

#endif /* _SYS_PCIIO_H_ */
