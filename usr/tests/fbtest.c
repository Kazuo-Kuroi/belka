/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * fbtest: a user-mode display driver for QEMU's standard VGA (1234:1111),
 * through its PCI handle, as the GPU process will drive a display: the
 * function claimed, and with it the display taken from the kernel's
 * console (which says so, once); its registers (the Bochs interface, in
 * BAR 2) mapped uncached and its identity read; a mode set, 640 by 480
 * at 32 bits; and the framebuffer (BAR 0, write-combining) drawn on and
 * read back. Then, claimed again and left running at the close
 * (PCIIOC_KEEP), the console takes its display back, and a third claim
 * takes it again. Prints "fbtest: N failures"; without such a function
 * "fbtest: no display function".
 */

#define _XOPEN_SOURCE 700

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../sys/sys/pciio.h"

static int failures;

#define CHECK(e)                                                        \
        do {                                                            \
                if (!(e)) {                                             \
                        printf("fbtest: %d: %s\n", __LINE__, #e);       \
                        failures++;                                     \
                }                                                       \
        } while (0)

/* The Bochs display interface: 16-bit registers at 0x500 in BAR 2. */
#define DISPI_BASE      0x500
#define DISPI_ID        0
#define DISPI_XRES      1
#define DISPI_YRES      2
#define DISPI_BPP       3
#define DISPI_ENABLE    4
#define DISPI_ON        0x01
#define DISPI_LFB       0x40

#define WIDTH           640
#define HEIGHT          480

static volatile uint8_t *mmio;

static uint16_t
dispi(unsigned int reg)
{
        return *(volatile uint16_t *)(volatile void *)(mmio + DISPI_BASE +
            2 * reg);
}

static void
set_dispi(unsigned int reg, uint16_t v)
{
        *(volatile uint16_t *)(volatile void *)(mmio + DISPI_BASE + 2 * reg) =
            v;
}

/* The display function's node: 0, or -1 if there is none. */
static int
find_display(char *path, size_t len)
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
                    pi.pi_vendor == 0x1234 && pi.pi_device == 0x1111)
                        found = 0;
                close(f);
        }
        closedir(d);
        return found;
}

/* How many lines of the message buffer say what. */
static int
said(const char *what)
{
        char cmd[128];
        FILE *f;
        int n = -1;

        snprintf(cmd, sizeof(cmd), "/sbin/dmesg | grep -c '%s'", what);
        f = popen(cmd, "r");
        if (f != NULL) {
                if (fscanf(f, "%d", &n) != 1)
                        n = -1;
                pclose(f);
        }
        return n;
}

/* How many times the console let a display go, and took one back. */
static int
taken(void)
{
        return said("the display is taken");
}

static int
back(void)
{
        return said("the display is back");
}

int
main(void)
{
        struct pci_ioinfo pi;
        volatile uint32_t *fb;
        char path[300];
        int fd, before, nback;
        uint16_t id;

        if (find_display(path, sizeof(path)) != 0) {
                printf("fbtest: no display function\n");
                return 0;
        }
        before = taken();
        nback = back();
        fd = open(path, O_RDWR);
        CHECK(fd >= 0);
        if (fd < 0)
                goto out;
        /* The console drew on it: it lets it go, and says so once. */
        CHECK(taken() == (before > 0 ? before : 1));
        CHECK(ioctl(fd, PCIIOC_INFO, &pi) == 0 && pi.pi_class == 0x03 &&
            pi.pi_bar[0].pb_size >= WIDTH * HEIGHT * 4 &&
            (pi.pi_bar[0].pb_flags & PCI_IOBAR_PREFETCH) != 0 &&
            pi.pi_bar[2].pb_size >= 4096);
        if ((pi.pi_flags & PCI_INFO_REMAPPED) != 0 &&
            (pi.pi_flags & PCI_INFO_INTREMAP) != 0)
                CHECK(ioctl(fd, PCIIOC_ENABLE, 0) == 0);
        /* (Without the IOMMU it stays as the firmware left it: decoding.) */

        mmio = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
            (off_t)(PCI_MAP_BAR(2) | PCI_MAP_UC));
        fb = mmap(NULL, WIDTH * HEIGHT * 4, PROT_READ | PROT_WRITE,
            MAP_SHARED, fd, (off_t)PCI_MAP_BAR(0));
        CHECK(mmio != MAP_FAILED && fb != MAP_FAILED);
        if (mmio == MAP_FAILED || fb == MAP_FAILED)
                goto out;

        /* Its interface, and a mode. */
        id = dispi(DISPI_ID);
        CHECK(id >= 0xb0c0 && id <= 0xb0c5);
        set_dispi(DISPI_ENABLE, 0);
        set_dispi(DISPI_XRES, WIDTH);
        set_dispi(DISPI_YRES, HEIGHT);
        set_dispi(DISPI_BPP, 32);
        set_dispi(DISPI_ENABLE, DISPI_ON | DISPI_LFB);
        CHECK(dispi(DISPI_XRES) == WIDTH && dispi(DISPI_YRES) == HEIGHT &&
            dispi(DISPI_BPP) == 32 &&
            (dispi(DISPI_ENABLE) & DISPI_ON) != 0);

        /* A picture: a gradient, drawn and read back. */
        for (unsigned int y = 0; y < HEIGHT; y++)
                for (unsigned int x = 0; x < WIDTH; x++)
                        fb[y * WIDTH + x] = (x * 255 / WIDTH) << 16 |
                            (y * 255 / HEIGHT) << 8 | 0x40;
        __asm__ volatile("sfence" : : : "memory");
        CHECK(fb[0] == 0x40 && fb[(HEIGHT - 1) * WIDTH + WIDTH - 1] ==
            ((uint32_t)(WIDTH - 1) * 255 / WIDTH << 16 |
            (uint32_t)(HEIGHT - 1) * 255 / HEIGHT << 8 | 0x40));
        close(fd);
        fd = -1;
        /* The display is not given back to the console. */
        CHECK(taken() == (before > 0 ? before : 1) && back() == nback);
        before = taken();

        /*
         * Claimed again (no display to take), and left running at the
         * close (PCIIOC_KEEP): the console takes its boot display back,
         * and a third claim takes it again. Without the IOMMU the kernel
         * will not leave the function running.
         */
        fd = open(path, O_RDWR);
        CHECK(fd >= 0 && taken() == before);
        if (fd < 0)
                goto out;
        if ((pi.pi_flags & PCI_INFO_REMAPPED) == 0) {
                CHECK(ioctl(fd, PCIIOC_KEEP, 0) == -1 && errno == EPERM);
                goto out;
        }
        CHECK(ioctl(fd, PCIIOC_KEEP, 0) == 0);
        close(fd);
        CHECK(back() == nback + 1 &&
            said("left running, as its claimant asked") > 0);
        fd = open(path, O_RDWR);
        CHECK(fd >= 0 && taken() == before + 1);
        if (fd >= 0)
                close(fd);
        fd = -1;
        CHECK(back() == nback + 1);
out:
        if (fd >= 0)
                close(fd);
        printf("fbtest: %d failures\n", failures);
        return failures;
}
