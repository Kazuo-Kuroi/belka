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
 * function stays held until the revoked file is closed. Without the
 * IOMMU only the refusal to enable it is tested. Prints "pcitest: N
 * failures"; without an edu device prints "pcitest: no edu device".
 */

#define _XOPEN_SOURCE 700

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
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

/* The edu function's node, in path; 0, or -1 if there is none. */
static int
find_edu(char *path, size_t len)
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
                    pi.pi_vendor == 0x1234 && pi.pi_device == 0x11e8)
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

int
main(void)
{
        struct pci_ioinfo pi;
        struct pci_iodma a, b;
        char path[300];
        uint8_t *pa, *pb;
        uint64_t n;
        pid_t pid;
        int fd, fd2, status;

        if (find_edu(path, sizeof(path)) != 0) {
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
        if ((pi.pi_flags & PCI_INFO_REMAPPED) == 0) {
                /* No IOMMU: it may not be let master the bus. */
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

        /* Its interrupt (MSI), counted by read. */
        CHECK(ioctl(fd, PCIIOC_IRQ, 0) == 0);
        w32(EDU_IRQRAISE, 1);
        CHECK(read(fd, &n, sizeof(n)) == (ssize_t)sizeof(n) && n >= 1);
        w32(EDU_IRQACK, 1);

        /* The claim ends: its mappings fault, and it is free again. */
        close(fd);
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
                CHECK(ioctl(fd2, PCIIOC_IRQ, 0) == 0);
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
