/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * libgfx: the device's interrupts, as counts per vector waited for by
 * poll() and read() on the handle.
 */

#define _XOPEN_SOURCE 700

#include <sys/types.h>
#include <sys/ioctl.h>

#include <errno.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>

#include "gfx.h"

int
gfx_irq_open(struct gfx_dev *gd, unsigned int want, int flags)
{
        struct pci_ioirq pq;

        memset(&pq, 0, sizeof(pq));
        pq.pq_want = want;
        pq.pq_flags = (flags & GFX_IRQ_INTX) != 0 ? PCI_IRQ_INTX : 0;
        if (ioctl(gd->gd_fd, PCIIOC_IRQ, &pq) != 0)
                return -1;
        gd->gd_nvec = (int)pq.pq_got;
        gd->gd_intx = (pq.pq_flags & PCI_IRQ_INTX) != 0;
        return gd->gd_nvec;
}

int
gfx_irq_wait(struct gfx_dev *gd, int ms, uint64_t *counts, unsigned int n)
{
        uint64_t got[PCI_IRQ_MAXVEC];
        struct pollfd p;
        ssize_t r;
        int any = 0, k;

        if (gd->gd_nvec == 0) {
                errno = EINVAL;
                return -1;
        }
        p.fd = gd->gd_fd;
        p.events = POLLIN;
        if ((k = poll(&p, 1, ms)) < 0)
                return -1;
        if (k == 0)
                return 0;
        if ((p.revents & POLLHUP) != 0) {
                errno = EIO;
                return -1;
        }
        r = read(gd->gd_fd, got, (size_t)gd->gd_nvec * sizeof(got[0]));
        if (r < 0)
                return -1;
        for (int i = 0; i < gd->gd_nvec; i++) {
                uint64_t c = i < r / (ssize_t)sizeof(got[0]) ? got[i] : 0;

                if (c != 0)
                        any++;
                if ((unsigned int)i < n)
                        counts[i] = c;
        }
        return any;
}

int
gfx_irq_unmask(struct gfx_dev *gd)
{
        return ioctl(gd->gd_fd, PCIIOC_IRQUNMASK, 0);
}
