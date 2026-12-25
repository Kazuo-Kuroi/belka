/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * PCI bus support.
 *
 * pci_init() walks the configuration space from bus 0, following
 * PCI-to-PCI bridges, and records every function with its BARs as the
 * firmware assigned them. Drivers are then matched against the devices.
 *
 * The driver interface is deliberately small for now; the plan is a
 * NetBSD-style autoconfiguration (match, attach, bus_space, bus_dma),
 * and the names here stay close to it to ease that move.
 *
 * Configuration space access is machine-dependent: pci_conf_read() and
 * pci_conf_write() below.
 */

#ifndef _DEV_PCI_PCIVAR_H_
#define _DEV_PCI_PCIVAR_H_

#include <stddef.h>
#include <stdint.h>

#include <sys/types.h>

#include <machine/types.h>

#include "dev/pci/pcireg.h"

#define PCI_MAXDEVICES  128

struct pci_bar {
        paddr_t         pb_addr;        /* 0 if not implemented */
        uint64_t        pb_size;
        int             pb_io;          /* I/O space rather than memory */
        int             pb_64;
        int             pb_prefetch;
};

struct pci_dev {
        uint8_t         pd_bus;
        uint8_t         pd_dev;
        uint8_t         pd_fn;
        uint8_t         pd_hdrtype;
        uint16_t        pd_vendor;
        uint16_t        pd_device;
        uint16_t        pd_subvendor;
        uint16_t        pd_subdevice;
        uint8_t         pd_class;
        uint8_t         pd_subclass;
        uint8_t         pd_progif;
        uint8_t         pd_revision;
        uint8_t         pd_intpin;
        struct pci_bar  pd_bar[PCI_NBARS];
        volatile uint32_t *pd_msix_table; /* mapped on first use */
        const char      *pd_driver;     /* attached driver, or NULL */
        void            *pd_softc;
        void            *pd_iommu;      /* its DMA domain, or NULL */
        void            *pd_user;       /* its user claim (pci_user.c) */
        const struct pci_driver *pd_detached; /* to give it back to */
};

struct pci_driver {
        const char      *pdr_name;
        int             (*pdr_match)(const struct pci_dev *);
        int             (*pdr_attach)(struct pci_dev *);
        /*
         * Optional: let the function go, for a user claim (pci_detach):
         * 0 with everything the driver had of it given back (its device
         * reset, interrupts, memory, its /dev nodes), or EBUSY while it
         * is in use. pdr_attach may later take it again.
         */
        int             (*pdr_detach)(struct pci_dev *);
};

/* Machine-dependent configuration space access; width is 1, 2, or 4. */
int pci_md_init(void);

/*
 * DMA through the IOMMU (machine-dependent: arch/amd64/amd64/vtd.c).
 * pci_md_iommu_init runs after the bus scan, before the drivers. A
 * driver loads every range it gives its device (rings, buffers, each
 * transfer's pages), at its physical address, and unloads it after;
 * the device reaches only what is loaded. Without an IOMMU, loading
 * does nothing. Any context; never sleeps.
 */
void pci_md_iommu_init(void);
/*
 * A function is being claimed by a user: its unit started, if it was
 * left off at boot (one that remaps only displays). 0, or -1.
 */
int pci_md_iommu_claim(struct pci_dev *);
int pci_dma_load(struct pci_dev *, paddr_t, size_t);
/* Aliases for pinned pages. Unload the returned device range when done. */
int pci_dma_iova(struct pci_dev *, const paddr_t *, size_t, uint64_t, paddr_t *);
void pci_dma_unload(struct pci_dev *, paddr_t, size_t);
/* Lists of pages, loaded or taken back with one invalidation. */
int pci_dma_load_pages(struct pci_dev *, const paddr_t *, size_t);
void pci_dma_unload_pages(struct pci_dev *, const paddr_t *, size_t);
int pci_dma_loaded(struct pci_dev *, paddr_t);
int pci_dma_remapped(const struct pci_dev *);
uint64_t pci_dma_faults(void);
void pci_dma_block(struct pci_dev *, int);

/* A kernel driver let go of for a user claim, and given back after. */
int pci_detach(struct pci_dev *);
void pci_reattach(struct pci_dev *);

/*
 * Interrupt remapping (the same file): a function's MSI and MSI-X
 * messages name entries only it may use (pci_md_msi_remap, from the
 * establish calls); without it they are left as they are.
 */
int pci_intr_remapped(const struct pci_dev *);
void pci_md_msi_remap(struct pci_dev *, uint64_t *, uint32_t *);
int pci_md_selftest_msi_forge(struct pci_dev *, int);
extern struct pci_dev *pci_attaching;   /* during pci_init's attaches */
extern int pci_attach_done;
uint32_t pci_conf_read(const struct pci_dev *, int, int);
void pci_conf_write(const struct pci_dev *, int, int, uint32_t);
/* The bridge whose secondary bus is bus, or NULL. */
const struct pci_dev *pci_bridge_to(unsigned int);
uint32_t pci_conf_read_bdf(int, int, int, int, int);
void pci_conf_write_bdf(int, int, int, int, int, uint32_t);

void pci_init(void);
unsigned int pci_ndevices(void);
struct pci_dev *pci_device(unsigned int);
struct pci_dev *pci_find(uint16_t, uint16_t, int);

/* Find capability id; returns its config offset, or 0. */
int pci_find_cap(const struct pci_dev *, int, int);

/* Map a memory BAR region uncached; returns the virtual address. */
void *pci_map_bar(const struct pci_dev *, int, uint64_t, size_t);

void pci_enable(const struct pci_dev *, int);

/*
 * Attach handler fn(arg) to MSI-X table entry entry of dev. Returns an
 * interrupt cookie for intr_disestablish(), or NULL.
 */
void *pci_msix_establish(struct pci_dev *, int, int, int (*)(void *),
    void *, const char *);
int pci_msix_count(const struct pci_dev *);

/* The same as pci_msix_establish, on CPU cpu if it can be (intr_cpu). */
void *pci_msix_establish_on(struct pci_dev *, int, int, int, int (*)(void *),
    void *, const char *);

/*
 * Attach handler fn(arg) to the device's one MSI vector, for a device
 * without MSI-X. Returns an interrupt cookie, or NULL (no MSI).
 */
void *pci_msi_establish(struct pci_dev *, int, int (*)(void *), void *,
    const char *);

/*
 * Attach handler fn(arg) to the device's INTx pin, routed by the ACPI
 * _PRT (the pin swizzled across bridges to a root bus). The line may be
 * shared: fn must say whether its device raised it. Returns a cookie,
 * or NULL if the device has no pin or ACPI does not route it.
 */
void *pci_intx_establish(struct pci_dev *, int, int (*)(void *), void *,
    const char *);

/* User claims of functions (pci_user.c), for devfs's /dev/pci. */
struct cred;
struct pollhead;
struct uio;
struct segdev_crargs;
void pciu_init(void);
int pciu_open(struct pci_dev *, int, struct cred *);
void pciu_close(struct pci_dev *, int);
int pciu_ioctl(struct pci_dev *, unsigned long, uint64_t, int, struct cred *);
int pciu_read(struct pci_dev *, struct uio *, int);
int pciu_poll(struct pci_dev *, short, short *, struct pollhead **);
void pciu_fault(unsigned int);
int pciu_map(struct pci_dev *, off_t, size_t, unsigned int, int,
    struct segdev_crargs *);

#endif /* _DEV_PCI_PCIVAR_H_ */
