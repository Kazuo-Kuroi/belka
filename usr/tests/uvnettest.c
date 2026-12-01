/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-30
 * SPDX-License-Identifier: MIT
 */

/*
 * uvnettest: a user-mode driver for a virtio-net function (virtio 1.0,
 * the modern PCI interface), through its PCI handle (<sys/pciio.h>),
 * as a GPU process will drive its device: the function the boot left
 * to user drivers (pciuser=) is claimed and enabled, its virtio
 * structures found in its configuration space and their BARs mapped
 * uncached, the device reset and its features agreed, a receive and a
 * transmit queue set up in DMA memory, and an MSI-X vector taken for
 * the receive queue. It then asks, by ARP, for the gateway of its own
 * user-mode network (10.0.3.2) and waits, by poll() and read() on the
 * handle, for the answer. Without the IOMMU only the refusal to enable
 * it is tested. Prints "uvnettest: N failures"; without such a function
 * "uvnettest: no user virtio-net function".
 */

#define _XOPEN_SOURCE 700

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../../sys/sys/pciio.h"

static int failures;

#define CHECK(e)                                                        \
        do {                                                            \
                if (!(e)) {                                             \
                        printf("uvnettest: %d: %s\n", __LINE__, #e);    \
                        failures++;                                     \
                }                                                       \
        } while (0)

/* virtio's PCI capabilities (vendor-specific, ID 9). */
#define VIRTIO_CAP_COMMON       1
#define VIRTIO_CAP_NOTIFY       2
#define VIRTIO_CAP_DEVICE       4

/* The common configuration structure. */
#define VC_DFSELECT     0x00
#define VC_DF           0x04
#define VC_GFSELECT     0x08
#define VC_GF           0x0c
#define VC_MSIX         0x10
#define VC_STATUS       0x14
#define VC_QSELECT      0x16
#define VC_QSIZE        0x18
#define VC_QMSIX        0x1a
#define VC_QENABLE      0x1c
#define VC_QNOTIFYOFF   0x1e
#define VC_QDESC        0x20
#define VC_QAVAIL       0x28
#define VC_QUSED        0x30

#define VS_ACK          0x01
#define VS_DRIVER       0x02
#define VS_DRIVER_OK    0x04
#define VS_FEATURES_OK  0x08

#define VF_MAC          ((uint64_t)1 << 5)
#define VF_VERSION_1    ((uint64_t)1 << 32)
#define VF_ACCESS_PLATFORM ((uint64_t)1 << 33)
#define NO_VECTOR       0xffff

#define QSIZE           16
#define BUFSIZE         2048
#define NETHDR          12              /* virtio_net_hdr, with VERSION_1 */
#define VRING_DESC_F_WRITE 2

struct vdesc {
        uint64_t        addr;
        uint32_t        len;
        uint16_t        flags;
        uint16_t        next;
};

/* One queue in one page: descriptors, then the available and used rings. */
struct vq {
        volatile struct vdesc *desc;
        volatile uint16_t *avail;       /* flags, idx, ring[QSIZE] */
        volatile uint32_t *used;        /* flags|idx, then {id, len} pairs */
        uint64_t        dva;
        volatile uint16_t *notify;
        uint16_t        lastused;
};

struct bar {
        volatile uint8_t *va;
        size_t          size;
};

static int fd;
static struct bar bars[PCI_NBARS_IO];
static volatile uint8_t *common, *devcfg, *notifybase;
static uint32_t notifymult;

static uint32_t
cfg(unsigned int reg, unsigned int width)
{
        struct pci_iocfg c = { reg, width, 0, 0 };

        return ioctl(fd, PCIIOC_CFGREAD, &c) == 0 ? c.pc_value : 0;
}

/* A BAR's mapping, made on first use; NULL if it cannot be. */
static volatile uint8_t *
bar(unsigned int n, const struct pci_ioinfo *pi)
{
        if (n >= PCI_NBARS_IO || pi->pi_bar[n].pb_size == 0 ||
            (pi->pi_bar[n].pb_flags & PCI_IOBAR_IO) != 0)
                return NULL;
        if (bars[n].va == NULL) {
                void *va = mmap(NULL, (size_t)pi->pi_bar[n].pb_size,
                    PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                    (off_t)(PCI_MAP_BAR(n) | PCI_MAP_UC));

                if (va == MAP_FAILED)
                        return NULL;
                bars[n].va = va;
                bars[n].size = (size_t)pi->pi_bar[n].pb_size;
        }
        return bars[n].va;
}

/* The virtio structures, from its vendor capabilities: 0, or -1. */
static int
find_structures(const struct pci_ioinfo *pi)
{
        int guard = 0;

        for (unsigned int p = cfg(0x34, 1) & 0xfc; p != 0 && guard++ < 48;
            p = cfg(p + 1, 1) & 0xfc) {
                unsigned int type, b;
                uint32_t off;
                volatile uint8_t *va;

                if (cfg(p, 1) != 0x09)
                        continue;
                type = cfg(p + 3, 1);
                b = cfg(p + 4, 1);
                off = cfg(p + 8, 4);
                if ((va = bar(b, pi)) == NULL)
                        continue;
                if (type == VIRTIO_CAP_COMMON)
                        common = va + off;
                else if (type == VIRTIO_CAP_NOTIFY) {
                        notifybase = va + off;
                        notifymult = cfg(p + 16, 4);
                } else if (type == VIRTIO_CAP_DEVICE)
                        devcfg = va + off;
        }
        return common != NULL && notifybase != NULL && devcfg != NULL ?
            0 : -1;
}

#define C8(o)   (*(volatile uint8_t *)(common + (o)))
#define C16(o)  (*(volatile uint16_t *)(volatile void *)(common + (o)))
#define C32(o)  (*(volatile uint32_t *)(volatile void *)(common + (o)))
#define C64(o)  (*(volatile uint64_t *)(volatile void *)(common + (o)))

/* Queue q set up in a page of DMA memory, its rings mapped at va. */
static int
setup_queue(struct vq *v, unsigned int q, volatile uint8_t *va, uint64_t dva,
    uint16_t vector)
{
        C16(VC_QSELECT) = (uint16_t)q;
        if (C16(VC_QSIZE) < QSIZE)
                return -1;
        C16(VC_QSIZE) = QSIZE;
        v->desc = (volatile struct vdesc *)(volatile void *)va;
        v->avail = (volatile uint16_t *)(volatile void *)(va + 256);
        v->used = (volatile uint32_t *)(volatile void *)(va + 512);
        v->dva = dva;
        v->lastused = 0;
        C64(VC_QDESC) = dva;
        C64(VC_QAVAIL) = dva + 256;
        C64(VC_QUSED) = dva + 512;
        C16(VC_QMSIX) = vector;
        if (C16(VC_QMSIX) != vector)
                return -1;              /* the vector was not taken */
        v->notify = (volatile uint16_t *)(volatile void *)(notifybase +
            (size_t)C16(VC_QNOTIFYOFF) * notifymult);
        C16(VC_QENABLE) = 1;
        return 0;
}

/* Offer descriptor d (already filled) on v, and tell the device. */
static void
offer(struct vq *v, unsigned int q, uint16_t d)
{
        uint16_t idx = v->avail[1];

        v->avail[2 + idx % QSIZE] = d;
        __asm__ volatile("mfence" : : : "memory");
        v->avail[1] = (uint16_t)(idx + 1);
        __asm__ volatile("mfence" : : : "memory");
        *v->notify = (uint16_t)q;
}

/* The function the boot left to user drivers: 0, or -1. */
static int
find_function(char *path, size_t len)
{
        DIR *d = opendir("/dev/pci");
        struct dirent *de;
        int found = -1;

        if (d == NULL)
                return -1;
        while (found < 0 && (de = readdir(d)) != NULL) {
                struct pci_ioinfo pi;
                int f;

                if (de->d_name[0] == '.')
                        continue;
                snprintf(path, len, "/dev/pci/%s", de->d_name);
                if ((f = open(path, O_RDONLY)) < 0)
                        continue;
                if (ioctl(f, PCIIOC_INFO, &pi) == 0 &&
                    pi.pi_vendor == 0x1af4 && pi.pi_device == 0x1041 &&
                    pi.pi_driver[0] == '\0')
                        found = 0;
                close(f);
        }
        closedir(d);
        return found;
}

int
main(void)
{
        static const uint8_t gateway[4] = { 10, 0, 3, 2 };
        static const uint8_t self[4] = { 10, 0, 3, 15 };
        struct pci_ioinfo pi;
        struct pci_iodma qdma, bdma;
        struct pci_ioirq pq;
        struct vq rx, tx;
        volatile uint8_t *qva, *bva;
        uint64_t df, counts[2];
        uint8_t mac[6], *pkt;
        char path[300];
        int answered = 0;

        if (find_function(path, sizeof(path)) != 0) {
                printf("uvnettest: no user virtio-net function\n");
                return 0;
        }
        fd = open(path, O_RDWR);
        CHECK(fd >= 0);
        if (fd < 0)
                goto out;
        CHECK(ioctl(fd, PCIIOC_INFO, &pi) == 0 && pi.pi_msix >= 2);
        if ((pi.pi_flags & PCI_INFO_REMAPPED) == 0 ||
            (pi.pi_flags & PCI_INFO_INTREMAP) == 0) {
                /* Not remapped: it may not be let master the bus. */
                CHECK(ioctl(fd, PCIIOC_ENABLE, 0) < 0 && errno == EPERM);
                goto out;
        }
        CHECK(ioctl(fd, PCIIOC_ENABLE, 0) == 0);
        CHECK(find_structures(&pi) == 0);
        if (common == NULL || notifybase == NULL || devcfg == NULL)
                goto out;

        /* Reset, then agree on the features: virtio 1.0, the IOMMU, MAC. */
        C8(VC_STATUS) = 0;
        for (int i = 0; i < 1000000 && C8(VC_STATUS) != 0; i++)
                continue;
        C8(VC_STATUS) = VS_ACK;
        C8(VC_STATUS) = VS_ACK | VS_DRIVER;
        C32(VC_DFSELECT) = 0;
        df = C32(VC_DF);
        C32(VC_DFSELECT) = 1;
        df |= (uint64_t)C32(VC_DF) << 32;
        CHECK((df & VF_VERSION_1) != 0 && (df & VF_ACCESS_PLATFORM) != 0);
        df &= VF_VERSION_1 | VF_ACCESS_PLATFORM | VF_MAC;
        C32(VC_GFSELECT) = 0;
        C32(VC_GF) = (uint32_t)df;
        C32(VC_GFSELECT) = 1;
        C32(VC_GF) = (uint32_t)(df >> 32);
        C8(VC_STATUS) = VS_ACK | VS_DRIVER | VS_FEATURES_OK;
        CHECK((C8(VC_STATUS) & VS_FEATURES_OK) != 0);
        for (int i = 0; i < 6; i++)
                mac[i] = devcfg[i];
        CHECK(mac[0] == 0x52 && mac[5] == 0x60);

        /* Two vectors: none for the configuration, one for receiving. */
        memset(&pq, 0, sizeof(pq));
        pq.pq_want = 2;
        CHECK(ioctl(fd, PCIIOC_IRQ, &pq) == 0 && pq.pq_got == 2 &&
            (pq.pq_flags & PCI_IRQ_MSIX) != 0);
        C16(VC_MSIX) = NO_VECTOR;

        /* The queues, in a page each, and their buffers. */
        memset(&qdma, 0, sizeof(qdma));
        qdma.pd_size = 8192;
        bdma = qdma;
        bdma.pd_size = 2 * QSIZE * BUFSIZE;
        CHECK(ioctl(fd, PCIIOC_DMAALLOC, &qdma) == 0);
        CHECK(ioctl(fd, PCIIOC_DMAALLOC, &bdma) == 0);
        qva = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
            (off_t)PCI_MAP_DMA(qdma.pd_id));
        bva = mmap(NULL, (size_t)bdma.pd_size, PROT_READ | PROT_WRITE,
            MAP_SHARED, fd, (off_t)PCI_MAP_DMA(bdma.pd_id));
        CHECK(qva != MAP_FAILED && bva != MAP_FAILED);
        if (qva == MAP_FAILED || bva == MAP_FAILED)
                goto out;
        CHECK(setup_queue(&rx, 0, qva, qdma.pd_dva, 1) == 0);
        CHECK(setup_queue(&tx, 1, qva + 4096, qdma.pd_dva + 4096,
            NO_VECTOR) == 0);
        if (rx.notify == NULL || tx.notify == NULL)
                goto out;
        C8(VC_STATUS) = VS_ACK | VS_DRIVER | VS_FEATURES_OK | VS_DRIVER_OK;

        /* Every receive buffer offered. */
        for (uint16_t i = 0; i < QSIZE; i++) {
                rx.desc[i].addr = bdma.pd_dva + (uint64_t)i * BUFSIZE;
                rx.desc[i].len = BUFSIZE;
                rx.desc[i].flags = VRING_DESC_F_WRITE;
                rx.desc[i].next = 0;
                offer(&rx, 0, i);
        }

        /* Who has 10.0.2.2? */
        pkt = (uint8_t *)(uintptr_t)(bva + (size_t)QSIZE * BUFSIZE);
        memset(pkt, 0, NETHDR + 60);
        memset(pkt + NETHDR, 0xff, 6);                  /* broadcast */
        memcpy(pkt + NETHDR + 6, mac, 6);
        pkt[NETHDR + 12] = 0x08;                        /* ARP */
        pkt[NETHDR + 13] = 0x06;
        {
                uint8_t *a = pkt + NETHDR + 14;
                static const uint8_t head[8] = { 0, 1, 8, 0, 6, 4, 0, 1 };

                memcpy(a, head, 8);                     /* a request */
                memcpy(a + 8, mac, 6);
                memcpy(a + 14, self, 4);
                memcpy(a + 24, gateway, 4);
        }
        tx.desc[0].addr = bdma.pd_dva + (uint64_t)QSIZE * BUFSIZE;
        tx.desc[0].len = NETHDR + 60;
        tx.desc[0].flags = 0;
        offer(&tx, 1, 0);

        /* The answer: its interrupt, by poll and read, then the frame. */
        for (int tries = 0; tries < 10 && !answered; tries++) {
                struct pollfd pfd = { fd, POLLIN, 0 };

                if (poll(&pfd, 1, 500) != 1)
                        continue;
                CHECK(read(fd, counts, sizeof(counts)) ==
                    (ssize_t)sizeof(counts) && counts[1] >= 1);
                /* The used ring's index is the high half of its first word. */
                while (rx.lastused != (uint16_t)(rx.used[0] >> 16)) {
                        unsigned int slot = rx.lastused % QSIZE;
                        uint32_t id = rx.used[1 + 2 * slot];
                        const uint8_t *f = (const uint8_t *)(uintptr_t)
                            (bva + (size_t)id * BUFSIZE) + NETHDR;

                        rx.lastused++;
                        if (f[12] == 0x08 && f[13] == 0x06 &&
                            f[14 + 7] == 2 &&           /* a reply */
                            memcmp(f + 14 + 14, gateway, 4) == 0 &&
                            memcmp(f + 14 + 18, mac, 6) == 0)
                                answered = 1;
                        offer(&rx, 0, (uint16_t)id);
                }
        }
        CHECK(answered);
        CHECK((tx.used[0] >> 16) == 1);         /* the request went */
        C8(VC_STATUS) = 0;                      /* reset it */
out:
        if (fd >= 0)
                close(fd);
        printf("uvnettest: %d failures\n", failures);
        return failures;
}
