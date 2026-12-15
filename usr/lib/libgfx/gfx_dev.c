/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * libgfx: the device, through its PCI handle: found, claimed, its
 * configuration space read, enabled, its BARs mapped, its watchdog.
 */

#define _XOPEN_SOURCE 700

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gfx.h"

int
gfx_find(unsigned int vendor, unsigned int device, unsigned int class,
    char *path, size_t len)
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
                    (vendor == 0xffff || pi.pi_vendor == vendor) &&
                    (device == 0xffff || pi.pi_device == device) &&
                    (class == 0xff || pi.pi_class == class))
                        found = 0;
                close(fd);
        }
        closedir(d);
        if (found < 0)
                errno = ENOENT;
        return found;
}

struct gfx_dev *
gfx_open(const char *path)
{
        struct gfx_dev *gd = calloc(1, sizeof(*gd));

        if (gd == NULL)
                return NULL;
        snprintf(gd->gd_path, sizeof(gd->gd_path), "%s", path);
        if ((gd->gd_fd = open(path, O_RDWR)) < 0) {
                free(gd);
                return NULL;
        }
        if (ioctl(gd->gd_fd, PCIIOC_INFO, &gd->gd_info) != 0) {
                int e = errno;

                close(gd->gd_fd);
                free(gd);
                errno = e;
                return NULL;
        }
        return gd;
}

void
gfx_close(struct gfx_dev *gd)
{
        for (int i = 0; i < PCI_NBARS_IO; i++)
                if (gd->gd_bar[i].gb_va != NULL)
                        (void)munmap((void *)(uintptr_t)gd->gd_bar[i].gb_va,
                            gd->gd_bar[i].gb_size);
        close(gd->gd_fd);
        free(gd);
}

int64_t
gfx_cfg_read(struct gfx_dev *gd, unsigned int reg, unsigned int width)
{
        struct pci_iocfg c = { reg, width, 0, 0 };

        if (ioctl(gd->gd_fd, PCIIOC_CFGREAD, &c) != 0)
                return -1;
        return c.pc_value;
}

int
gfx_enable(struct gfx_dev *gd)
{
        return ioctl(gd->gd_fd, PCIIOC_ENABLE, 0);
}

int
gfx_keep(struct gfx_dev *gd)
{
        return ioctl(gd->gd_fd, PCIIOC_KEEP, 0);
}

volatile uint8_t *
gfx_map(struct gfx_dev *gd, int n, int flags)
{
        const struct pci_iobar *b;
        void *va;

        if (n < 0 || n >= PCI_NBARS_IO) {
                errno = EINVAL;
                return NULL;
        }
        if (gd->gd_bar[n].gb_va != NULL)
                return gd->gd_bar[n].gb_va;
        b = &gd->gd_info.pi_bar[n];
        if (b->pb_size == 0 || (b->pb_flags & PCI_IOBAR_IO) != 0) {
                errno = ENXIO;
                return NULL;
        }
        va = mmap(NULL, (size_t)b->pb_size, PROT_READ | PROT_WRITE,
            MAP_SHARED, gd->gd_fd, (off_t)(PCI_MAP_BAR(n) |
            ((flags & GFX_MAP_UC) != 0 ? PCI_MAP_UC : 0)));
        if (va == MAP_FAILED)
                return NULL;
        gd->gd_bar[n].gb_va = va;
        gd->gd_bar[n].gb_size = (size_t)b->pb_size;
        return gd->gd_bar[n].gb_va;
}

int
gfx_watchdog(struct gfx_dev *gd, unsigned int ms)
{
        uint32_t v = ms;

        return ioctl(gd->gd_fd, PCIIOC_WATCHDOG, &v);
}

int
gfx_pet(struct gfx_dev *gd)
{
        return ioctl(gd->gd_fd, PCIIOC_PET, 0);
}

int
gfx_console_lend(struct gfx_dev *gd, const struct pci_iocons *pc)
{
        return ioctl(gd->gd_fd, PCIIOC_CONSOLE, pc);
}

int
gfx_console_reclaim(struct gfx_dev *gd)
{
        struct pci_iocons pc;

        memset(&pc, 0, sizeof(pc));
        return ioctl(gd->gd_fd, PCIIOC_CONSOLE, &pc);
}
