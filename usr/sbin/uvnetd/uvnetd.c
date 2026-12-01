/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-30
 * SPDX-License-Identifier: MIT
 */

/*
 * uvnetd: a user-mode driver for a virtio-net function, serving the
 * system through a user Ethernet interface (<sys/uether.h>).
 *
 *      uvnetd [-fv] [-u unit] [-P pidfile] /dev/pci/B:DD.F
 *
 * It claims the function through its PCI handle (<sys/pciio.h>), sets
 * it up (virtio 1.0, the modern PCI interface: its structures mapped
 * uncached, a receive and a transmit queue in DMA memory, an MSI-X
 * vector for receiving), gives /dev/ue<unit> the device's station
 * address, and then moves frames: what the device receives is written
 * to /dev/uether<unit>, and what the interface sends is read from it
 * and given to the device. It waits on both with poll(), and pets the
 * claim's watchdog as it goes, so that the kernel takes the device back
 * if it stops. Told of the interface's state (POLLPRI, UETHER_GETSTATE),
 * it gives the device the receive filter the stack asks for through its
 * control queue, if it has one: promiscuous, every group, or the groups
 * enabled (its MAC table); with -v it says so. SIGTERM or SIGINT
 * resets the device and ends it; so does the claim being revoked.
 *
 * Without -f it detaches once the device is up. The function must have
 * no kernel driver (the boot's pciuser= leaves one to user drivers).
 */

#define _XOPEN_SOURCE 700

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../../../sys/sys/pciio.h"
#include "../../../sys/sys/uether.h"

static const char *prog = "uvnetd";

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
#define VF_CTRL_VQ      ((uint64_t)1 << 17)
#define VF_CTRL_RX      ((uint64_t)1 << 18)
#define VF_VERSION_1    ((uint64_t)1 << 32)
#define VF_ACCESS_PLATFORM ((uint64_t)1 << 33)
#define NO_VECTOR       0xffff

#define QSIZE           32
#define BUFSIZE         2048
#define NETHDR          12              /* virtio_net_hdr, with VERSION_1 */
#define MAXFRAME        1514
#define VRING_DESC_F_NEXT 1
#define VRING_DESC_F_WRITE 2
#define CTRL_RX         0               /* the control queue's class */
#define CTRL_RX_PROMISC 0               /* and its commands */
#define CTRL_RX_ALLMULTI 1
#define CTRL_MAC        1               /* the MAC filter class */
#define CTRL_MAC_TABLE_SET 0
#define WATCHDOG_MS     3000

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
        volatile uint16_t *notify;
        unsigned int    index;
        uint16_t        lastused;
};

static int pcifd = -1, uefd = -1;
static volatile uint8_t *common, *devcfg, *notifybase;
static uint32_t notifymult;
static volatile sig_atomic_t stopping;
static int verbose;

static void
die(const char *what)
{
        fprintf(stderr, "%s: %s%s%s\n", prog, what, errno != 0 ? ": " : "",
            errno != 0 ? strerror(errno) : "");
        exit(1);
}

static uint32_t
cfg(unsigned int reg, unsigned int width)
{
        struct pci_iocfg c = { reg, width, 0, 0 };

        return ioctl(pcifd, PCIIOC_CFGREAD, &c) == 0 ? c.pc_value : 0;
}

/* The virtio structures, from the vendor capabilities, their BARs mapped. */
static void
find_structures(const struct pci_ioinfo *pi)
{
        volatile uint8_t *bars[PCI_NBARS_IO] = { NULL };
        int guard = 0;

        for (unsigned int p = cfg(0x34, 1) & 0xfc; p != 0 && guard++ < 48;
            p = cfg(p + 1, 1) & 0xfc) {
                unsigned int type = cfg(p + 3, 1), b = cfg(p + 4, 1);
                uint32_t off = cfg(p + 8, 4);

                if (cfg(p, 1) != 0x09 || b >= PCI_NBARS_IO ||
                    pi->pi_bar[b].pb_size == 0 ||
                    (pi->pi_bar[b].pb_flags & PCI_IOBAR_IO) != 0)
                        continue;
                if (bars[b] == NULL) {
                        void *va = mmap(NULL, (size_t)pi->pi_bar[b].pb_size,
                            PROT_READ | PROT_WRITE, MAP_SHARED, pcifd,
                            (off_t)(PCI_MAP_BAR(b) | PCI_MAP_UC));

                        if (va == MAP_FAILED)
                                die("cannot map its registers");
                        bars[b] = va;
                }
                if (type == VIRTIO_CAP_COMMON)
                        common = bars[b] + off;
                else if (type == VIRTIO_CAP_NOTIFY) {
                        notifybase = bars[b] + off;
                        notifymult = cfg(p + 16, 4);
                } else if (type == VIRTIO_CAP_DEVICE)
                        devcfg = bars[b] + off;
        }
        if (common == NULL || notifybase == NULL || devcfg == NULL) {
                errno = 0;
                die("not a modern virtio device");
        }
}

#define C8(o)   (*(volatile uint8_t *)(common + (o)))
#define C16(o)  (*(volatile uint16_t *)(volatile void *)(common + (o)))
#define C32(o)  (*(volatile uint32_t *)(volatile void *)(common + (o)))
#define C64(o)  (*(volatile uint64_t *)(volatile void *)(common + (o)))

static void
setup_queue(struct vq *v, unsigned int q, volatile uint8_t *va, uint64_t dva,
    uint16_t vector)
{
        C16(VC_QSELECT) = (uint16_t)q;
        errno = 0;
        if (C16(VC_QSIZE) < QSIZE)
                die("its queues are too small");
        C16(VC_QSIZE) = QSIZE;
        v->desc = (volatile struct vdesc *)(volatile void *)va;
        v->avail = (volatile uint16_t *)(volatile void *)(va + 1024);
        v->used = (volatile uint32_t *)(volatile void *)(va + 2048);
        v->index = q;
        v->lastused = 0;
        C64(VC_QDESC) = dva;
        C64(VC_QAVAIL) = dva + 1024;
        C64(VC_QUSED) = dva + 2048;
        C16(VC_QMSIX) = vector;
        if (C16(VC_QMSIX) != vector)
                die("its queue did not take the vector");
        v->notify = (volatile uint16_t *)(volatile void *)(notifybase +
            (size_t)C16(VC_QNOTIFYOFF) * notifymult);
        C16(VC_QENABLE) = 1;
}

/* Offer descriptor d (filled in) on v, and tell the device. */
static void
offer(struct vq *v, uint16_t d)
{
        uint16_t idx = v->avail[1];

        v->avail[2 + idx % QSIZE] = d;
        __asm__ volatile("mfence" : : : "memory");
        v->avail[1] = (uint16_t)(idx + 1);
        __asm__ volatile("mfence" : : : "memory");
        *v->notify = (uint16_t)v->index;
}

/* The used ring's index: the high half of its first word. */
static uint16_t
used_idx(const struct vq *v)
{
        return (uint16_t)(v->used[0] >> 16);
}

/* The control queue, if the device has one, and its buffer. */
static struct vq ctl;
static volatile uint8_t *ctlbuf;        /* header, data at 16, answer at 1024 */
static uint64_t ctldva;
static int hasctl;

/* What the device was last told (-1: nothing yet, so tell it). */
static int dev_promisc = -1, dev_allmulti = -1, dev_nmulti = -1;
static uint8_t dev_multi[UETHER_MAXMULTI][6];

/*
 * One command on the control queue (class, command, len bytes of
 * data), waiting up to a second for the device's answer: 0 if it took
 * it.
 */
static int
ctl_command(uint8_t class, uint8_t cmd, const void *data, size_t len)
{
        uint16_t before = used_idx(&ctl);

        ctlbuf[0] = class;
        ctlbuf[1] = cmd;
        memcpy((void *)(uintptr_t)(ctlbuf + 16), data, len);
        ctlbuf[1024] = 0xff;                    /* its answer, written over */
        ctl.desc[0].addr = ctldva;
        ctl.desc[0].len = 2;
        ctl.desc[0].flags = VRING_DESC_F_NEXT;
        ctl.desc[0].next = 1;
        ctl.desc[1].addr = ctldva + 16;
        ctl.desc[1].len = (uint32_t)len;
        ctl.desc[1].flags = VRING_DESC_F_NEXT;
        ctl.desc[1].next = 2;
        ctl.desc[2].addr = ctldva + 1024;
        ctl.desc[2].len = 1;
        ctl.desc[2].flags = VRING_DESC_F_WRITE;
        ctl.desc[2].next = 0;
        offer(&ctl, 0);
        for (int i = 0; i < 1000 && used_idx(&ctl) == before; i++) {
                struct timespec ts = { 0, 1000000 };

                (void)nanosleep(&ts, NULL);
        }
        ctl.lastused = used_idx(&ctl);
        return used_idx(&ctl) != before && ctlbuf[1024] == 0 ? 0 : -1;
}

/* A receive-mode switch (promiscuous, every group): 0, or -1. */
static int
set_rx(unsigned int unit, uint8_t cmd, int on, int *was, const char *what)
{
        uint8_t v = (uint8_t)(on != 0);

        if (on == *was)
                return 0;
        if (ctl_command(CTRL_RX, cmd, &v, 1) != 0) {
                fprintf(stderr, "%s: ue%u: the device refused %s %s\n",
                    prog, unit, what, on ? "on" : "off");
                return -1;
        }
        *was = on;
        if (verbose)
                fprintf(stderr, "%s: ue%u: %s %s\n", prog, unit, what,
                    on ? "on" : "off");
        return 0;
}

/*
 * The device's group filter: no unicast addresses beyond its own, and
 * the groups given (VIRTIO_NET_CTRL_MAC_TABLE_SET).
 */
static void
set_groups(unsigned int unit, const struct uether_state *us)
{
        uint8_t table[8 + UETHER_MAXMULTI * 6];
        uint32_t zero = 0, n = us->us_nmulti;

        if ((int)n == dev_nmulti &&
            memcmp(dev_multi, us->us_multi, (size_t)n * 6) == 0)
                return;
        memcpy(table, &zero, 4);                /* the unicast table */
        memcpy(table + 4, &n, 4);               /* the group table */
        memcpy(table + 8, us->us_multi, (size_t)n * 6);
        if (ctl_command(CTRL_MAC, CTRL_MAC_TABLE_SET, table,
            8 + (size_t)n * 6) != 0) {
                fprintf(stderr, "%s: ue%u: the device refused its groups\n",
                    prog, unit);
                return;
        }
        dev_nmulti = (int)n;
        memcpy(dev_multi, us->us_multi, (size_t)n * 6);
        if (verbose)
                fprintf(stderr, "%s: ue%u: %u groups\n", prog, unit, n);
}

/* The interface's state, from the kernel, given to the device. */
static void
set_state(unsigned int unit)
{
        struct uether_state us;

        if (ioctl(uefd, UETHER_GETSTATE, &us) != 0)
                return;
        if (us.us_nmulti > UETHER_MAXMULTI)
                us.us_nmulti = UETHER_MAXMULTI;
        if (!hasctl) {
                if (verbose && (us.us_flags != 0 || us.us_nmulti != 0))
                        fprintf(stderr, "%s: ue%u: the device has no control "
                            "queue: it takes what it takes\n", prog, unit);
                return;
        }
        (void)set_rx(unit, CTRL_RX_PROMISC,
            (us.us_flags & UETHER_PROMISC) != 0, &dev_promisc,
            "promiscuous");
        (void)set_rx(unit, CTRL_RX_ALLMULTI,
            (us.us_flags & UETHER_ALLMULTI) != 0, &dev_allmulti,
            "every group");
        set_groups(unit, &us);
}

static void
on_signal(int sig)
{
        (void)sig;
        stopping = 1;
}

static void
usage(void)
{
        fprintf(stderr, "usage: %s [-fv] [-u unit] [-P pidfile] "
            "/dev/pci/B:DD.F\n", prog);
        exit(2);
}

int
main(int argc, char **argv)
{
        struct pci_ioinfo pi;
        struct pci_iodma qdma, bdma;
        struct pci_ioirq pq;
        struct uether_addr ua;
        struct sigaction sa;
        struct vq rx, tx;
        volatile uint8_t *qva, *bva;
        uint64_t df, counts[2];
        uint16_t txfree[QSIZE];
        unsigned int ntxfree = 0, unit = 0;
        const char *pidfile = NULL;
        char uepath[32], ready = 'r';
        int foreground = 0, readyfd = -1, c;
        uint32_t wd = WATCHDOG_MS;

        while ((c = getopt(argc, argv, "fvu:P:")) != -1) {
                switch (c) {
                case 'f':
                        foreground = 1;
                        break;
                case 'u':
                        unit = (unsigned int)strtoul(optarg, NULL, 10);
                        break;
                case 'v':
                        verbose = 1;
                        break;
                case 'P':
                        pidfile = optarg;
                        break;
                default:
                        usage();
                }
        }
        if (optind != argc - 1 || unit >= UETHER_UNITS)
                usage();

        /* Detached, the parent waits until the device is up, or not. */
        if (!foreground) {
                int fds[2];
                pid_t pid = -1;

                if (pipe(fds) != 0 || (pid = fork()) < 0)
                        die("cannot detach");
                if (pid > 0) {
                        close(fds[1]);
                        exit(read(fds[0], &ready, 1) == 1 ? 0 : 1);
                }
                close(fds[0]);
                readyfd = fds[1];
                (void)setsid();
        }

        if ((pcifd = open(argv[optind], O_RDWR)) < 0)
                die(argv[optind]);
        if (ioctl(pcifd, PCIIOC_INFO, &pi) != 0)
                die("not a PCI handle");
        errno = 0;
        if (pi.pi_vendor != 0x1af4 || pi.pi_device != 0x1041)
                die("not a virtio-net function (modern)");
        if (ioctl(pcifd, PCIIOC_ENABLE, 0) != 0)
                die("cannot enable it (is the IOMMU on?)");
        if (ioctl(pcifd, PCIIOC_WATCHDOG, &wd) != 0)
                die("cannot set its watchdog");
        find_structures(&pi);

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
        errno = 0;
        if ((df & VF_VERSION_1) == 0 || (df & VF_MAC) == 0)
                die("it lacks virtio 1.0 or a station address");
        df &= VF_VERSION_1 | VF_ACCESS_PLATFORM | VF_MAC |
            ((df & VF_CTRL_RX) != 0 ? VF_CTRL_VQ | VF_CTRL_RX : 0);
        C32(VC_GFSELECT) = 0;
        C32(VC_GF) = (uint32_t)df;
        C32(VC_GFSELECT) = 1;
        C32(VC_GF) = (uint32_t)(df >> 32);
        C8(VC_STATUS) = VS_ACK | VS_DRIVER | VS_FEATURES_OK;
        if ((C8(VC_STATUS) & VS_FEATURES_OK) == 0)
                die("it refused the features");
        memset(&ua, 0, sizeof(ua));
        for (int i = 0; i < 6; i++)
                ua.ua_addr[i] = devcfg[i];

        /* Two vectors: none for the configuration, one for receiving. */
        memset(&pq, 0, sizeof(pq));
        pq.pq_want = 2;
        if (ioctl(pcifd, PCIIOC_IRQ, &pq) != 0 || pq.pq_got != 2)
                die("no MSI-X vectors");
        C16(VC_MSIX) = NO_VECTOR;

        /* The queues, in a page each, and their buffers. */
        memset(&qdma, 0, sizeof(qdma));
        qdma.pd_size = 3 * 4096;          /* receive, transmit, control */
        bdma = qdma;
        bdma.pd_size = (2 * QSIZE + 1) * BUFSIZE;
        if (ioctl(pcifd, PCIIOC_DMAALLOC, &qdma) != 0 ||
            ioctl(pcifd, PCIIOC_DMAALLOC, &bdma) != 0)
                die("no DMA memory");
        qva = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, pcifd,
            (off_t)PCI_MAP_DMA(qdma.pd_id));
        bva = mmap(NULL, (size_t)bdma.pd_size, PROT_READ | PROT_WRITE,
            MAP_SHARED, pcifd, (off_t)PCI_MAP_DMA(bdma.pd_id));
        if (qva == MAP_FAILED || bva == MAP_FAILED)
                die("cannot map its DMA memory");
        setup_queue(&rx, 0, qva, qdma.pd_dva, 1);
        setup_queue(&tx, 1, qva + 4096, qdma.pd_dva + 4096, NO_VECTOR);
        if ((df & VF_CTRL_VQ) != 0) {
                setup_queue(&ctl, 2, qva + 8192, qdma.pd_dva + 8192,
                    NO_VECTOR);
                ctlbuf = bva + (size_t)2 * QSIZE * BUFSIZE;
                ctldva = bdma.pd_dva + (uint64_t)2 * QSIZE * BUFSIZE;
                hasctl = 1;
        }
        C8(VC_STATUS) = VS_ACK | VS_DRIVER | VS_FEATURES_OK | VS_DRIVER_OK;
        for (uint16_t i = 0; i < QSIZE; i++) {
                rx.desc[i].addr = bdma.pd_dva + (uint64_t)i * BUFSIZE;
                rx.desc[i].len = BUFSIZE;
                rx.desc[i].flags = VRING_DESC_F_WRITE;
                rx.desc[i].next = 0;
                offer(&rx, i);
                txfree[ntxfree++] = i;
        }

        /* The interface. */
        snprintf(uepath, sizeof(uepath), "/dev/uether%u", unit);
        if ((uefd = open(uepath, O_RDWR)) < 0)
                die(uepath);
        if (ioctl(uefd, UETHER_SETADDR, &ua) != 0)
                die("cannot give the interface its address");
        set_state(unit);                     /* as the interface stands */

        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_signal;
        sigemptyset(&sa.sa_mask);
        (void)sigaction(SIGTERM, &sa, NULL);
        (void)sigaction(SIGINT, &sa, NULL);
        if (pidfile != NULL) {
                FILE *f = fopen(pidfile, "w");

                if (f != NULL) {
                        fprintf(f, "%ld\n", (long)getpid());
                        fclose(f);
                }
        }
        if (readyfd >= 0) {
                (void)write(readyfd, &ready, 1);
                close(readyfd);
        }

        while (!stopping) {
                struct pollfd p[2] = {
                        { pcifd, POLLIN, 0 },
                        { uefd, (short)((ntxfree != 0 ? POLLIN : 0) |
                            POLLPRI), 0 },
                };

                /* Sent frames' descriptors come back. */
                while (tx.lastused != used_idx(&tx)) {
                        txfree[ntxfree++] = (uint16_t)
                            tx.used[1 + 2 * (tx.lastused % QSIZE)];
                        tx.lastused++;
                }
                if (poll(p, 2, 500) < 0 && errno != EINTR)
                        die("poll");
                if (ioctl(pcifd, PCIIOC_PET, 0) != 0 ||
                    (p[0].revents & POLLHUP) != 0) {
                        errno = 0;
                        die("the device was taken back");
                }
                if ((p[0].revents & POLLIN) != 0)
                        (void)read(pcifd, counts, sizeof(counts));

                /* Received frames, to the interface. */
                while (rx.lastused != used_idx(&rx)) {
                        unsigned int slot = rx.lastused % QSIZE;
                        uint16_t id = (uint16_t)rx.used[1 + 2 * slot];
                        uint32_t len = rx.used[2 + 2 * slot];

                        if (id < QSIZE && len > NETHDR &&
                            len - NETHDR <= MAXFRAME)
                                (void)write(uefd, (const void *)(uintptr_t)
                                    (bva + (size_t)id * BUFSIZE + NETHDR),
                                    len - NETHDR);
                        rx.lastused++;
                        if (id < QSIZE)
                                offer(&rx, id);
                }

                /* The stack wants every frame, or no longer. */
                if ((p[1].revents & POLLPRI) != 0)
                        set_state(unit);

                /* A frame the interface sends, to the device. */
                if ((p[1].revents & POLLIN) != 0 && ntxfree != 0) {
                        uint16_t d = txfree[ntxfree - 1];
                        uint8_t *buf = (uint8_t *)(uintptr_t)(bva +
                            (size_t)(QSIZE + d) * BUFSIZE);
                        ssize_t n;

                        memset(buf, 0, NETHDR);
                        n = read(uefd, buf + NETHDR, MAXFRAME);
                        if (n > 0) {
                                ntxfree--;
                                tx.desc[d].addr = bdma.pd_dva +
                                    (uint64_t)(QSIZE + d) * BUFSIZE;
                                tx.desc[d].len = (uint32_t)(NETHDR + n);
                                tx.desc[d].flags = 0;
                                offer(&tx, d);
                        }
                }
        }
        C8(VC_STATUS) = 0;                      /* reset it */
        if (pidfile != NULL)
                (void)unlink(pidfile);
        return 0;
}
