/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-30
 * SPDX-License-Identifier: MIT
 */

/*
 * pcitest: a user-mode driver for QEMU's edu device (1234:11e8),
 * through its PCI handle (<sys/pciio.h>): found under /dev/pci, claimed
 * (and a second claim refused), its BAR mapped; the identity, liveness
 * and factorial registers; DMA memory below its 28-bit limit, a page
 * moved to the device and back by its DMA engine; its MSI raised and
 * read; then the claim closed: the mappings fault, and the function can
 * be claimed again; and a claim revoked through another open: a waiting
 * read and the claim's calls fail with EIO, its mapping faults, and the
 * function stays held until the revoked file is closed. Its interrupt
 * polled, a storm of them masked until read, its configuration writes
 * kept from the header and its MSI capability; a claim whose device
 * keeps faulting revoked; the claimant's watchdog, petted and then let
 * lapse; the pinned memory cap; the line (INTx), masked by each
 * interrupt until unmasked; a scattered allocation of 8 MB, the
 * device's DMA between two of its pages; a DMA allocation shared as a
 * descriptor with a child, and taken back with the claim; the reset
 * each function had at its claim's end (edu, alone behind its root
 * port, by its bus; virtio-rng, a PCI Express endpoint, by
 * function-level reset); and MSI-X vectors on the virtio-rng function.
 * Without the IOMMU only the refusal to enable it is tested. Prints
 * "pcitest: N failures"; without an edu device "pcitest: no edu device".
 */

#define _XOPEN_SOURCE 700

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../../sys/sys/pciio.h"

#define EDU_ID          0x00
#define EDU_LIVE        0x04
#define EDU_FACT        0x08
#define EDU_STATUS      0x20
#define EDU_IRQRAISE    0x60
#define EDU_IRQACK      0x64
#define EDU_DMASRC      0x80
#define EDU_DMADST      0x88
#define EDU_DMACNT      0x90
#define EDU_DMACMD      0x98
#define EDU_BUF         0x40000         /* its own memory, 4 KB */
#define EDU_DMA_START   1
#define EDU_DMA_TODEV   0               /* from RAM to edu */
#define EDU_DMA_FROMDEV 2

static int failures;

#define CHECK(e)                                                        \
        do {                                                            \
                if (!(e)) {                                             \
                        printf("pcitest: %d: %s\n", __LINE__, #e);      \
                        failures++;                                     \
                }                                                       \
        } while (0)

static volatile uint8_t *regs;

static uint32_t
r32(unsigned int off)
{
        return *(volatile uint32_t *)(volatile void *)(regs + off);
}

static void
w32(unsigned int off, uint32_t v)
{
        *(volatile uint32_t *)(volatile void *)(regs + off) = v;
}

static void
w64(unsigned int off, uint64_t v)
{
        *(volatile uint64_t *)(volatile void *)(regs + off) = v;
}

static uint64_t
r64(unsigned int off)
{
        return *(volatile uint64_t *)(volatile void *)(regs + off);
}

/* The node of a function vendor:device, in path; 0, or -1 if none. */
static int
find_dev(unsigned int vendor, unsigned int device, char *path, size_t len)
{
        DIR *d = opendir("/dev/pci");
        struct dirent *de;
        int found = -1;

        if (d == NULL)
                return -1;
        while (found < 0 && (de = readdir(d)) != NULL) {
                struct pci_ioinfo pi;
                int fd;

                if (de->d_name[0] == '.')
                        continue;
                snprintf(path, len, "/dev/pci/%s", de->d_name);
                if ((fd = open(path, O_RDONLY)) < 0)
                        continue;
                if (ioctl(fd, PCIIOC_INFO, &pi) == 0 &&
                    pi.pi_vendor == vendor && pi.pi_device == device)
                        found = 0;
                close(fd);
        }
        closedir(d);
        return found;
}

static int
dma(uint64_t src, uint64_t dst, uint64_t cmd)
{
        w64(EDU_DMASRC, src);
        w64(EDU_DMADST, dst);
        w64(EDU_DMACNT, 4096);
        w64(EDU_DMACMD, cmd | EDU_DMA_START);
        for (int i = 0; i < 100000 && (r64(EDU_DMACMD) & 1) != 0; i++)
                continue;
        return (r64(EDU_DMACMD) & 1) == 0 ? 0 : -1;
}

/* A capability's offset, by its ID: or -1. */
static int
find_cap(int fd, unsigned int id)
{
        struct pci_iocfg c = { 0x34, 1, 0, 0 };
        int guard = 0;

        if (ioctl(fd, PCIIOC_CFGREAD, &c) != 0)
                return -1;
        for (unsigned int p = c.pc_value & 0xfc; p != 0 && guard++ < 48;) {
                c.pc_reg = p;
                c.pc_width = 2;
                if (ioctl(fd, PCIIOC_CFGREAD, &c) != 0)
                        return -1;
                if ((c.pc_value & 0xff) == id)
                        return (int)p;
                p = (c.pc_value >> 8) & 0xfc;
        }
        return -1;
}

/* A dword past the header that no capability uses: or 0. */
static uint32_t
free_dword(int fd)
{
        for (uint32_t r = 0x40; r < 0x100; r += 4) {
                struct pci_iocfg c = { 0x34, 1, 0, 0 };
                int used = 0, guard = 0;

                if (ioctl(fd, PCIIOC_CFGREAD, &c) != 0)
                        return 0;
                for (unsigned int p = c.pc_value & 0xfc; p != 0 &&
                    guard++ < 48;) {
                        /* 60 bytes covers the longest kept (PCIe). */
                        if (r + 4 > p && r < p + 60)
                                used = 1;
                        c.pc_reg = p + 1;
                        if (ioctl(fd, PCIIOC_CFGREAD, &c) != 0)
                                return 0;
                        p = c.pc_value & 0xfc;
                }
                if (!used)
                        return r;
        }
        return 0;
}

/* MSI-X on a virtio function no driver has (virtio-rng): vectors given. */
static void
msix_test(void)
{
        struct pci_ioinfo pi;
        struct pci_ioirq pq;
        struct pollfd pfd;
        char path[300];
        int fd;

        if (find_dev(0x1af4, 0x1044, path, sizeof(path)) != 0) {
                printf("pcitest: no virtio-rng device\n");
                failures++;
                return;
        }
        if ((fd = open(path, O_RDWR)) < 0) {
                CHECK(fd >= 0);
                return;
        }
        CHECK(ioctl(fd, PCIIOC_INFO, &pi) == 0 && pi.pi_msix >= 2);
        CHECK(ioctl(fd, PCIIOC_ENABLE, 0) == 0);
        memset(&pq, 0, sizeof(pq));
        pq.pq_want = 2;
        CHECK(ioctl(fd, PCIIOC_IRQ, &pq) == 0 && pq.pq_got == 2 &&
            (pq.pq_flags & PCI_IRQ_MSIX) != 0);
        pfd.fd = fd;
        pfd.events = POLLIN;
        CHECK(poll(&pfd, 1, 0) == 0);           /* none raised */
        close(fd);
        if ((fd = open(path, O_RDONLY)) >= 0) {   /* reset as it ended */
                /* A PCI Express endpoint: function-level reset. */
                CHECK(ioctl(fd, PCIIOC_INFO, &pi) == 0 &&
                    pi.pi_reset == PCI_RESET_FLR &&
                    pi.pi_lastreset == pi.pi_reset);
                close(fd);
        }
        fd = open(path, O_RDWR);                /* let go, and again */
        CHECK(fd >= 0);
        if (fd >= 0) {
                pq.pq_want = PCI_IRQ_MAXVEC + 8;
                CHECK(ioctl(fd, PCIIOC_IRQ, &pq) == 0 &&
                    pq.pq_got == (pi.pi_msix < PCI_IRQ_MAXVEC ? pi.pi_msix :
                    PCI_IRQ_MAXVEC));
                close(fd);
        }
}

/*
 * The line (INTx), asked for although edu has MSI: an interrupt masks
 * it at the function until the claimant unmasks it; unmasked with its
 * cause still there, it interrupts again at once (it is level-
 * triggered); with the cause cleared first, not until the next.
 */
static void
intx_test(const char *path)
{
        struct pci_ioirq pq;
        struct pollfd pfd;
        uint64_t n;
        int fd = open(path, O_RDWR);

        CHECK(fd >= 0);
        if (fd < 0)
                return;
        CHECK(ioctl(fd, PCIIOC_ENABLE, 0) == 0);
        regs = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
            (off_t)PCI_MAP_BAR(0));
        memset(&pq, 0, sizeof(pq));
        pq.pq_want = 1;
        pq.pq_flags = PCI_IRQ_INTX;
        CHECK(regs != MAP_FAILED && ioctl(fd, PCIIOC_IRQ, &pq) == 0 &&
            pq.pq_got == 1 && pq.pq_flags == PCI_IRQ_INTX);
        if (regs == MAP_FAILED) {
                close(fd);
                return;
        }
        pfd.fd = fd;
        pfd.events = POLLIN;
        CHECK(poll(&pfd, 1, 0) == 0);
        w32(EDU_IRQRAISE, 1);
        CHECK(poll(&pfd, 1, 2000) == 1 && read(fd, &n, sizeof(n)) ==
            (ssize_t)sizeof(n) && n == 1);
        CHECK(poll(&pfd, 1, 300) == 0);        /* masked, though asserted */
        CHECK(ioctl(fd, PCIIOC_IRQUNMASK, 0) == 0);
        CHECK(poll(&pfd, 1, 2000) == 1 && read(fd, &n, sizeof(n)) ==
            (ssize_t)sizeof(n) && n >= 1);   /* still asserted */
        w32(EDU_IRQACK, 1);                     /* the cause cleared */
        CHECK(ioctl(fd, PCIIOC_IRQUNMASK, 0) == 0);
        CHECK(poll(&pfd, 1, 300) == 0);
        w32(EDU_IRQRAISE, 1);
        CHECK(poll(&pfd, 1, 2000) == 1 && read(fd, &n, sizeof(n)) ==
            (ssize_t)sizeof(n) && n == 1);
        w32(EDU_IRQACK, 1);
        CHECK(ioctl(fd, PCIIOC_IRQUNMASK, 0) == 0);
        close(fd);
}

/*
 * A scattered allocation, larger than a contiguous one may be: its
 * pages' addresses, each below the device's reach, and the device's
 * DMA moving a page from one of them to another, as seen through the
 * claimant's one mapping of it all.
 */
static void
sg_test(const char *path, uint32_t flags)
{
        static uint64_t addrs[2048];
        struct pci_iodma s;
        struct pci_ioinfo pi;
        uint64_t limit = (flags & PCI_DMA_IOVA) != 0 ?
            (1u << 24) - 1 : (1u << 28) - 1;
        struct pci_iopages pp;
        size_t size = 8 * 1024 * 1024;
        volatile uint8_t *p;
        int fd = open(path, O_RDWR), sorted = 1;

        CHECK(fd >= 0);
        if (fd < 0)
                return;
        CHECK(ioctl(fd, PCIIOC_ENABLE, 0) == 0);
        regs = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
            (off_t)PCI_MAP_BAR(0));
        memset(&s, 0, sizeof(s));
        s.pd_size = size;
        s.pd_limit = limit;
        s.pd_flags = flags & ~PCI_DMA_SG;
        CHECK(ioctl(fd, PCIIOC_DMAALLOC, &s) < 0 && errno == EINVAL);
        s.pd_flags = flags;
        CHECK(regs != MAP_FAILED && ioctl(fd, PCIIOC_DMAALLOC, &s) == 0 &&
            s.pd_size == size);
        memset(&pp, 0, sizeof(pp));
        pp.pp_id = s.pd_id;
        pp.pp_count = 4;
        pp.pp_addrs = (uint64_t)(uintptr_t)addrs;
        CHECK(ioctl(fd, PCIIOC_DMAPAGES, &pp) == 0 && pp.pp_count == 2048 &&
            addrs[0] == s.pd_dva);
        pp.pp_count = 2048;
        CHECK(ioctl(fd, PCIIOC_DMAPAGES, &pp) == 0 && pp.pp_count == 2048);
        for (int i = 0; i < 2048; i++) {
                CHECK((addrs[i] & 4095) == 0 && addrs[i] <= limit);
                if ((flags & PCI_DMA_IOVA) != 0)
                        CHECK(addrs[i] == s.pd_dva + (uint64_t)i * 4096);
                if (i > 0 && addrs[i] == addrs[i - 1])
                        sorted = 0;
        }
        CHECK(sorted);
        p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
            (off_t)PCI_MAP_DMA(s.pd_id));
        CHECK(p != MAP_FAILED);
        if (p != MAP_FAILED && regs != MAP_FAILED) {
                for (int i = 0; i < 4096; i++)
                        p[1000 * 4096 + i] = (uint8_t)(i * 5 + 1);
                CHECK(dma(addrs[1000], EDU_BUF, EDU_DMA_TODEV) == 0);
                CHECK(dma(EDU_BUF, addrs[2000], EDU_DMA_FROMDEV) == 0);
                for (int i = 0; i < 4096; i++)
                        if (p[2000 * 4096 + i] != (uint8_t)(i * 5 + 1)) {
                                CHECK(p[2000 * 4096 + i] ==
                                    (uint8_t)(i * 5 + 1));
                                break;
                        }
        }
        CHECK(ioctl(fd, PCIIOC_DMAFREE, &s.pd_id) == 0);
        if ((flags & PCI_DMA_IOVA) != 0) {
                uint64_t base = s.pd_dva;

                /* Failed placement still releases the pinned pages. */
                s.pd_limit = size - 1;
                CHECK(ioctl(fd, PCIIOC_DMAALLOC, &s) < 0 && errno == ENOMEM);
                CHECK(ioctl(fd, PCIIOC_INFO, &pi) == 0 && pi.pi_pinned == 0);
                s.pd_limit = limit;
                CHECK(ioctl(fd, PCIIOC_DMAALLOC, &s) == 0 && s.pd_dva == base);
                CHECK(ioctl(fd, PCIIOC_DMAFREE, &s.pd_id) == 0);
        }
        close(fd);
}

/*
 * Pinned memory has a cap: the system's (a quarter of memory), or the
 * claim's own, lower, which PCIIOC_PINLIMIT sets.
 */
static void
pin_test(const char *path)
{
        struct pci_ioinfo pi;
        struct pci_iodma a, b, c;
        uint64_t mb = 1024 * 1024, none = 0;
        int fd = open(path, O_RDWR);

        CHECK(fd >= 0);
        if (fd < 0)
                return;
        CHECK(ioctl(fd, PCIIOC_INFO, &pi) == 0 && pi.pi_pinned == 0 &&
            pi.pi_pinlimit >= 16 * mb);
        CHECK(ioctl(fd, PCIIOC_PINLIMIT, &mb) == 0);
        CHECK(ioctl(fd, PCIIOC_INFO, &pi) == 0 && pi.pi_pinlimit == mb);
        memset(&a, 0, sizeof(a));
        a.pd_size = mb / 2;
        b = a;
        c = a;
        c.pd_size = 4096;
        CHECK(ioctl(fd, PCIIOC_DMAALLOC, &a) == 0);
        CHECK(ioctl(fd, PCIIOC_DMAALLOC, &b) == 0);
        CHECK(ioctl(fd, PCIIOC_DMAALLOC, &c) < 0 && errno == ENOMEM);
        CHECK(ioctl(fd, PCIIOC_DMAFREE, &a.pd_id) == 0);
        CHECK(ioctl(fd, PCIIOC_DMAALLOC, &c) == 0);
        CHECK(ioctl(fd, PCIIOC_INFO, &pi) == 0 &&
            pi.pi_pinned == mb / 2 + 4096);
        CHECK(ioctl(fd, PCIIOC_PINLIMIT, &none) == 0);
        CHECK(ioctl(fd, PCIIOC_INFO, &pi) == 0 && pi.pi_pinlimit > mb);
        close(fd);
}

/*
 * The claimant's watchdog: petted within its period, the claim lives;
 * left alone, it is revoked.
 */
static void
watchdog_test(const char *path)
{
        uint32_t ms = 300;
        int fd = open(path, O_RDWR);

        CHECK(fd >= 0);
        if (fd < 0)
                return;
        CHECK(ioctl(fd, PCIIOC_WATCHDOG, &ms) == 0);
        for (int i = 0; i < 8; i++) {
                struct timespec ts = { 0, 100000000 };

                (void)nanosleep(&ts, NULL);
                CHECK(ioctl(fd, PCIIOC_PET, 0) == 0);
        }
        CHECK(ioctl(fd, PCIIOC_ENABLE, 0) == 0);        /* still alive */
        sleep(1);
        CHECK(ioctl(fd, PCIIOC_PET, 0) < 0 && errno == EIO);
        close(fd);
}

/*
 * A DMA allocation shared as a descriptor: a forked child maps it and
 * sees what the claimant wrote, and the claimant sees its reply; read
 * is refused; once the claim ends, the child's mapping faults and the
 * descriptor maps nothing more.
 */
static void
export_test(const char *path)
{
        struct pci_iodma a;
        struct pci_ioexport pe;
        volatile uint8_t *p, *q;
        int fd = open(path, O_RDWR), up[2], down[2], status;
        char c;
        pid_t pid;

        CHECK(fd >= 0);
        if (fd < 0)
                return;
        memset(&a, 0, sizeof(a));
        a.pd_size = 8192;
        CHECK(ioctl(fd, PCIIOC_DMAALLOC, &a) == 0);
        p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
            (off_t)PCI_MAP_DMA(a.pd_id));
        CHECK(p != MAP_FAILED);
        memset(&pe, 0, sizeof(pe));
        pe.pe_id = a.pd_id + 100;
        CHECK(ioctl(fd, PCIIOC_DMAEXPORT, &pe) < 0 && errno == ENOENT);
        pe.pe_id = a.pd_id;
        CHECK(ioctl(fd, PCIIOC_DMAEXPORT, &pe) == 0 && pe.pe_fd >= 0 &&
            pe.pe_size == 8192);
        if (p == MAP_FAILED || pe.pe_fd < 0) {
                close(fd);
                return;
        }
        p[4096] = 0x5c;
        CHECK(read(pe.pe_fd, &c, 1) < 0 && errno == ENXIO);
        CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED, pe.pe_fd, 8192) ==
            MAP_FAILED);                        /* beyond it */
        CHECK(pipe(up) == 0 && pipe(down) == 0);
        if ((pid = fork()) == 0) {
                close(fd);              /* the claim is the parent's alone */
                q = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED,
                    pe.pe_fd, 0);
                if (q == MAP_FAILED || q[4096] != 0x5c)
                        _exit(1);
                q[0] = 0xa7;                    /* the reply */
                (void)write(up[1], "r", 1);
                (void)read(down[0], &c, 1);     /* the claim has ended */
                c = (char)q[0];                 /* faults */
                _exit(2);
        }
        CHECK(read(up[0], &c, 1) == 1);
        CHECK(p[0] == 0xa7);
        close(fd);                              /* the claim ends */
        CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED, pe.pe_fd, 0) ==
            MAP_FAILED && errno == EIO);
        (void)write(down[1], "g", 1);
        CHECK(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status));
        close(pe.pe_fd);
        close(up[0]);
        close(up[1]);
        close(down[0]);
        close(down[1]);
}

/*
 * A claim whose device keeps faulting is revoked: its DMA aimed at
 * memory it was given and then gave back, PCI_FAULT_LIMIT times over,
 * from a child (its mapping goes when the claim does).
 */
static void
fault_test(const char *path)
{
        struct pci_ioinfo pi;
        struct pci_iodma a;
        pid_t pid;
        int fd = open(path, O_RDWR), status;

        CHECK(fd >= 0);
        if (fd < 0)
                return;
        CHECK(ioctl(fd, PCIIOC_ENABLE, 0) == 0);
        regs = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
            (off_t)PCI_MAP_BAR(0));
        memset(&a, 0, sizeof(a));
        a.pd_size = 4096;
        a.pd_flags = PCI_DMA_SG | PCI_DMA_IOVA;
        a.pd_limit = (1u << 28) - 1;
        CHECK(regs != MAP_FAILED && ioctl(fd, PCIIOC_DMAALLOC, &a) == 0 &&
            ioctl(fd, PCIIOC_DMAFREE, &a.pd_id) == 0);
        if (regs == MAP_FAILED)
                return;
        if ((pid = fork()) == 0) {
                for (int i = 0; i < 4 * PCI_FAULT_LIMIT; i++)
                        (void)dma(EDU_BUF, a.pd_dva, EDU_DMA_FROMDEV);
                _exit(0);
        }
        CHECK(waitpid(pid, &status, 0) == pid);
        sleep(1);
        CHECK(ioctl(fd, PCIIOC_ENABLE, 0) < 0 && errno == EIO);
        CHECK(ioctl(fd, PCIIOC_INFO, &pi) == 0 &&
            pi.pi_faults >= PCI_FAULT_LIMIT);
        close(fd);
}

int
main(void)
{
        struct pci_ioinfo pi;
        struct pci_iodma a, b;
        struct pci_ioirq pq;
        struct pci_iocfg cfg;
        struct pollfd pfd;
        char path[300];
        uint8_t *pa, *pb;
        uint64_t n, two[2];
        pid_t pid;
        int fd, fd2, status, msi;

        if (find_dev(0x1234, 0x11e8, path, sizeof(path)) != 0) {
                printf("pcitest: no edu device\n");
                return 0;
        }
        fd = open(path, O_RDWR);
        CHECK(fd >= 0);
        if (fd < 0) {
                printf("pcitest: %d failures\n", failures);
                return failures;
        }
        CHECK(open(path, O_RDWR) < 0 && errno == EBUSY);
        CHECK(ioctl(fd, PCIIOC_INFO, &pi) == 0 &&
            (pi.pi_flags & PCI_INFO_CLAIMED) != 0 &&
            pi.pi_bar[0].pb_size >= 1024 * 1024 && pi.pi_driver[0] == '\0');
        if ((pi.pi_flags & PCI_INFO_REMAPPED) == 0 ||
            (pi.pi_flags & PCI_INFO_INTREMAP) == 0) {
                /* Not remapped: it may not be let master the bus. */
                CHECK(ioctl(fd, PCIIOC_ENABLE, 0) < 0 && errno == EPERM);
                close(fd);
                printf("pcitest: %d failures\n", failures);
                return failures;
        }
        CHECK(ioctl(fd, PCIIOC_ENABLE, 0) == 0);
        regs = mmap(NULL, 1024 * 1024, PROT_READ | PROT_WRITE, MAP_SHARED,
            fd, (off_t)PCI_MAP_BAR(0));
        CHECK(regs != MAP_FAILED);
        CHECK(mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd,
            (off_t)PCI_MAP_BAR(0)) == MAP_FAILED);      /* shared only */
        if (regs == MAP_FAILED) {
                printf("pcitest: %d failures\n", failures);
                return failures;
        }

        /* Its registers. */
        CHECK((r32(EDU_ID) & 0xff) == 0xed);
        w32(EDU_LIVE, 0x12345678);
        CHECK(r32(EDU_LIVE) == ~(uint32_t)0x12345678);
        w32(EDU_FACT, 5);
        for (int i = 0; i < 100000 && (r32(EDU_STATUS) & 1) != 0; i++)
                continue;
        CHECK(r32(EDU_FACT) == 120);

        /* DMA, through the IOMMU, below its 28-bit reach. */
        memset(&a, 0, sizeof(a));
        a.pd_size = 4096;
        a.pd_limit = (1u << 28) - 1;
        b = a;
        CHECK(ioctl(fd, PCIIOC_DMAALLOC, &a) == 0 &&
            a.pd_dva + 4096 <= (1u << 28));
        CHECK(ioctl(fd, PCIIOC_DMAALLOC, &b) == 0 && b.pd_id != a.pd_id);
        pa = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
            (off_t)PCI_MAP_DMA(a.pd_id));
        pb = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
            (off_t)PCI_MAP_DMA(b.pd_id));
        CHECK(pa != MAP_FAILED && pb != MAP_FAILED);
        if (pa != MAP_FAILED && pb != MAP_FAILED) {
                for (int i = 0; i < 4096; i++)
                        pa[i] = (uint8_t)(i * 7 + 3);
                memset(pb, 0, 4096);
                CHECK(dma(a.pd_dva, EDU_BUF, EDU_DMA_TODEV) == 0);
                CHECK(dma(EDU_BUF, b.pd_dva, EDU_DMA_FROMDEV) == 0);
                CHECK(memcmp(pa, pb, 4096) == 0);
                /* Freed: its mapping goes with it. */
                CHECK(ioctl(fd, PCIIOC_DMAFREE, &b.pd_id) == 0);
                CHECK(ioctl(fd, PCIIOC_DMAFREE, &b.pd_id) < 0 &&
                    errno == ENOENT);
        }

        /* Its interrupt (one MSI, though four were asked), polled, read. */
        CHECK(read(fd, &n, sizeof(n)) < 0 && errno == EINVAL);
        memset(&pq, 0, sizeof(pq));
        pq.pq_want = 4;
        CHECK(ioctl(fd, PCIIOC_IRQ, &pq) == 0 && pq.pq_got == 1 &&
            (pq.pq_flags & PCI_IRQ_MSIX) == 0);
        CHECK(ioctl(fd, PCIIOC_IRQ, &pq) < 0 && errno == EBUSY);
        pfd.fd = fd;
        pfd.events = POLLIN;
        CHECK(poll(&pfd, 1, 0) == 0);
        w32(EDU_IRQRAISE, 1);
        CHECK(poll(&pfd, 1, 2000) == 1 && (pfd.revents & POLLIN) != 0);
        CHECK(read(fd, two, sizeof(two)) == (ssize_t)sizeof(two[0]) &&
            two[0] >= 1);                       /* one vector, one count */
        w32(EDU_IRQACK, 1);

        /* A storm: masked once PCI_IRQ_STORM are unread, then read. */
        for (int i = 0; i < 200000; i++) {
                w32(EDU_IRQRAISE, 1);
                if (i % 256 == 255 && ioctl(fd, PCIIOC_INFO, &pi) == 0 &&
                    pi.pi_storms != 0)
                        break;
        }
        CHECK(ioctl(fd, PCIIOC_INFO, &pi) == 0 && pi.pi_storms == 1);
        CHECK(read(fd, &n, sizeof(n)) == (ssize_t)sizeof(n) &&
            n >= PCI_IRQ_STORM);
        w32(EDU_IRQACK, 1);
        w32(EDU_IRQRAISE, 1);                   /* unmasked by the read */
        CHECK(read(fd, &n, sizeof(n)) == (ssize_t)sizeof(n) && n >= 1);
        w32(EDU_IRQACK, 1);

        /* Configuration writes: not the header, nor its MSI capability. */
        cfg.pc_reg = 0x04;
        cfg.pc_width = 2;
        cfg.pc_value = 0;
        CHECK(ioctl(fd, PCIIOC_CFGWRITE, &cfg) < 0 && errno == EPERM);
        msi = find_cap(fd, 0x05);
        CHECK(msi >= 0x40);
        cfg.pc_reg = (uint32_t)msi + 4;
        cfg.pc_width = 4;
        CHECK(ioctl(fd, PCIIOC_CFGWRITE, &cfg) < 0 && errno == EPERM);
        cfg.pc_reg = free_dword(fd);
        CHECK(cfg.pc_reg != 0 && ioctl(fd, PCIIOC_CFGWRITE, &cfg) == 0);
        cfg.pc_reg = 0x41;
        CHECK(ioctl(fd, PCIIOC_CFGWRITE, &cfg) < 0 && errno == EINVAL);

        /* The claim ends: its mappings fault, and it is free again. */
        close(fd);
        /* Reset as it ended: behind its own root port, by its bus. */
        if ((fd2 = open(path, O_RDONLY)) >= 0) {
                CHECK(ioctl(fd2, PCIIOC_INFO, &pi) == 0 &&
                    pi.pi_reset == PCI_RESET_BUS &&
                    pi.pi_lastreset == PCI_RESET_BUS);
                close(fd2);
        }
        if ((pid = fork()) == 0) {
                volatile uint32_t v = r32(EDU_ID);

                (void)v;
                _exit(0);                       /* it should not get here */
        }
        CHECK(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status));
        if (pa != MAP_FAILED && (pid = fork()) == 0) {
                volatile uint8_t v = pa[0];     /* the DMA memory too */

                (void)v;
                _exit(0);
        }
        if (pa != MAP_FAILED)
                CHECK(waitpid(pid, &status, 0) == pid &&
                    WIFSIGNALED(status));

        /* Claimed again, then revoked through another open. */
        fd2 = open(path, O_RDWR);
        CHECK(fd2 >= 0);
        if (fd2 >= 0) {
                int look = open(path, O_RDONLY);

                CHECK(ioctl(fd2, PCIIOC_ENABLE, 0) == 0);
                regs = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED,
                    fd2, (off_t)PCI_MAP_BAR(0));
                CHECK(regs != MAP_FAILED &&
                    (r32(EDU_ID) & 0xff) == 0xed);
                pq.pq_want = 1;
                CHECK(ioctl(fd2, PCIIOC_IRQ, &pq) == 0);
                if ((pid = fork()) == 0) {
                        /* Waiting for an interrupt when it is revoked. */
                        _exit(read(fd2, &n, sizeof(n)) < 0 &&
                            errno == EIO ? 0 : 1);
                }
                sleep(1);
                CHECK(look >= 0 && ioctl(look, PCIIOC_REVOKE, 0) == 0);
                CHECK(waitpid(pid, &status, 0) == pid &&
                    WIFEXITED(status) && WEXITSTATUS(status) == 0);
                CHECK(ioctl(fd2, PCIIOC_ENABLE, 0) < 0 && errno == EIO);
                CHECK(ioctl(fd2, PCIIOC_DMAALLOC, &a) < 0 && errno == EIO);
                CHECK(read(fd2, &n, sizeof(n)) < 0 && errno == EIO);
                pfd.fd = fd2;
                pfd.events = POLLIN;
                CHECK(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLHUP) != 0);
                CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd2,
                    (off_t)PCI_MAP_BAR(0)) == MAP_FAILED);
                if (regs != MAP_FAILED && (pid = fork()) == 0) {
                        volatile uint32_t v = r32(EDU_ID);

                        (void)v;
                        _exit(0);
                }
                if (regs != MAP_FAILED)
                        CHECK(waitpid(pid, &status, 0) == pid &&
                            WIFSIGNALED(status));
                /* Still held by the revoked file: not yet free. */
                CHECK(open(path, O_RDWR) < 0 && errno == EBUSY);
                close(fd2);
                if (look >= 0)
                        close(look);
                fd2 = open(path, O_RDWR);
                CHECK(fd2 >= 0);
                if (fd2 >= 0)
                        close(fd2);
        }

        pin_test(path);
        sg_test(path, PCI_DMA_SG);
        sg_test(path, PCI_DMA_SG | PCI_DMA_IOVA);
        intx_test(path);
        watchdog_test(path);
        export_test(path);
        fault_test(path);
        msix_test();

        /* An ordinary user may not claim it. */
        if ((pid = fork()) == 0) {
                if (setuid(100) != 0)
                        _exit(2);
                _exit(open(path, O_RDWR) < 0 ? 0 : 1);
        }
        CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
            WEXITSTATUS(status) == 0);

        printf("pcitest: %d failures\n", failures);
        return failures;
}
