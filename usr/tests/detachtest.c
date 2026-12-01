/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-30
 * SPDX-License-Identifier: MIT
 */

/*
 * detachtest: a function taken from its kernel driver for a user claim,
 * and given back. Of the kernel's virtio-net functions, the one whose
 * interface is plumbed (vionet0) cannot be claimed (EBUSY); the other
 * (vionet1) can: while it is claimed it has no driver and /dev/vionet1
 * is gone, and when the claim ends both are back. Nor can the virtio
 * disk be claimed: its driver cannot let it go. Then uvnetd takes that
 * function from its driver to serve ue1, which pings its network's
 * gateway, and once uvnetd ends the kernel driver has it again (the
 * driving needs the IOMMU; without it, only the taking is tested).
 * Prints "detachtest: N failures".
 */

#define _XOPEN_SOURCE 700

#include <sys/types.h>
#include <sys/ioctl.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../sys/sys/pciio.h"

static int failures;

#define CHECK(e)                                                        \
        do {                                                            \
                if (!(e)) {                                             \
                        printf("detachtest: %d: %s\n", __LINE__, #e);   \
                        failures++;                                     \
                }                                                       \
        } while (0)

/* pi for the node at path; 0, or -1. */
static int
info(const char *path, struct pci_ioinfo *pi)
{
        int fd = open(path, O_RDONLY), r;

        if (fd < 0)
                return -1;
        r = ioctl(fd, PCIIOC_INFO, pi);
        close(fd);
        return r;
}

static int
exists(const char *path)
{
        return access(path, F_OK) == 0;
}

int
main(void)
{
        DIR *d = opendir("/dev/pci");
        struct dirent *de;
        struct pci_ioinfo pi;
        char path[300], free_fn[300] = "", cmd[600];
        int busy = 0, taken = 0, disk = 0, remapped = 0;

        CHECK(d != NULL);
        if (d == NULL)
                goto out;
        CHECK(exists("/dev/vionet0") && exists("/dev/vionet1"));
        while ((de = readdir(d)) != NULL) {
                int fd;

                if (de->d_name[0] == '.')
                        continue;
                snprintf(path, sizeof(path), "/dev/pci/%s", de->d_name);
                if (info(path, &pi) != 0 || pi.pi_vendor != 0x1af4 ||
                    strcmp(pi.pi_driver, "virtio") != 0)
                        continue;
                if (pi.pi_device == 0x1042 && !disk) {
                        /* The disk's driver cannot let it go. */
                        disk = 1;
                        CHECK(open(path, O_RDWR) < 0 && errno == EBUSY);
                        continue;
                }
                if (pi.pi_device != 0x1041)
                        continue;
                if ((fd = open(path, O_RDWR)) < 0) {
                        CHECK(errno == EBUSY);  /* vionet0: plumbed */
                        busy++;
                        continue;
                }
                /* vionet1: taken from its driver while claimed. */
                taken++;
                snprintf(free_fn, sizeof(free_fn), "%s", path);
                CHECK(ioctl(fd, PCIIOC_INFO, &pi) == 0 &&
                    pi.pi_driver[0] == '\0' &&
                    (pi.pi_flags & PCI_INFO_CLAIMED) != 0);
                remapped = (pi.pi_flags & PCI_INFO_REMAPPED) != 0 &&
                    (pi.pi_flags & PCI_INFO_INTREMAP) != 0;
                CHECK(!exists("/dev/vionet1") && exists("/dev/vionet0"));
                close(fd);
                CHECK(info(path, &pi) == 0 &&
                    strcmp(pi.pi_driver, "virtio") == 0);
                CHECK(exists("/dev/vionet1"));
        }
        closedir(d);
        CHECK(busy == 1 && taken == 1 && disk == 1);
        if (free_fn[0] == '\0' || !remapped)
                goto out;

        /* A user driver takes it from the kernel's, then gives it back. */
        snprintf(cmd, sizeof(cmd), "/usr/sbin/uvnetd -u 1 -P "
            "/tmp/detachtest.pid %s", free_fn);
        CHECK(system(cmd) == 0);
        CHECK(info(free_fn, &pi) == 0 && pi.pi_driver[0] == '\0' &&
            !exists("/dev/vionet1"));
        CHECK(system("/sbin/netcfg attach ue1 && "
            "/sbin/netcfg addr ue1 10.0.4.15/24 && "
            "/usr/bin/ping -c 2 10.0.4.2 >/dev/null") == 0);
        (void)system("/sbin/netcfg addr ue1 none");
        /* Gone, and its claim with it. */
        CHECK(system("p=$(cat /tmp/detachtest.pid); kill $p && "
            "while kill -0 $p 2>/dev/null; do sleep 1; done") == 0);
        CHECK(info(free_fn, &pi) == 0 &&
            strcmp(pi.pi_driver, "virtio") == 0 && exists("/dev/vionet1"));
out:
        printf("detachtest: %d failures\n", failures);
        return failures;
}
