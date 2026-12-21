/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-21
 * SPDX-License-Identifier: MIT
 */

/*
 * -n: the filesets of a root other than the running one, on a disk's
 * partition that has a file system already, XFS or ext2. It is mounted
 * on a directory of its own, which becomes the working directory, and so
 * the root of the base's paths (sysinstall.h). Nothing runs there, so
 * every change is made at once, -u's too. The release, its keys and
 * sysinstall.conf are the running system's.
 *
 * The rest makes it a system that boots:
 *
 *   - When the kernel fileset is new or changed, its kernel and boot
 *     loader are copied to the EFI system partition of the same disk,
 *     found by its type in the disk's GUID partition table, and a menu
 *     that starts it is written there, if it has none.
 *   - When world is new, its etc/vfstab is made to name the partition as
 *     the root, with its type, and the ESP at /stand/efi.
 *
 * Both name the partition as the running system does (vd1p2). A disk
 * that is to boot as another (vd0p2, alone) needs them changed.
 */

#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "sysinstall.h"

#define EFI             "stand/efi"
#define MENU            EFI "/boot/limine/limine.conf"
#define VFSTAB          "etc/vfstab"
#define MNTTAB          "/etc/mnttab"
#define GPT_MAX         1024

int other_root;

static char mnt[] = "/tmp/sysinstall.XXXXXX";
static char *part;              /* vd1p2 */
static char *disk;              /* vd1 */
static char fstype[16];
static int esp_mounted;

/* The ESP's type, as it is laid out on the disk. */
static const uint8_t esp_type[16] = {
        0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
        0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b
};

static uint32_t
le32(const uint8_t *p)
{
        return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
            (uint32_t)p[3] << 24;
}

static uint64_t
le64(const uint8_t *p)
{
        return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32;
}

static void
umount_esp(void)
{
        char *path;

        if (!esp_mounted)
                return;
        esp_mounted = 0;
        path = path_of(mnt, EFI);
        if (!run_prog("/sbin/umount", path, NULL))
                warn_("%s is still mounted", path);
        free(path);
}

/* At the end, whatever it is: nothing is left mounted. */
static void
close_root(void)
{
        long fd, max = sysconf(_SC_OPEN_MAX);

        /*
         * Nothing may be open there: the lock, or a file an error left
         * open on the way out.
         */
        for (fd = 3; fd < (max > 0 && max < 4096 ? max : 4096); fd++)
                (void)close((int)fd);
        if (chdir("/") == -1)
                return;
        umount_esp();
        if (!run_prog("/sbin/umount", mnt, NULL))
                warn_("%s is still mounted", mnt);
        else
                (void)rmdir(mnt);
}

/* The type mnttab gives what is mounted at dir. */
static void
type_of(const char *dir)
{
        char *text = read_file(MNTTAB, 1 << 20, NULL), *line, *next;
        char *special, *at, *type;

        if (text == NULL)
                die("%s: %s", MNTTAB, strerror(errno));
        for (line = text; line != NULL; line = next) {
                if ((next = strchr(line, '\n')) != NULL)
                        *next++ = '\0';
                if ((special = strtok(line, " \t")) == NULL ||
                    (at = strtok(NULL, " \t")) == NULL ||
                    (type = strtok(NULL, " \t")) == NULL ||
                    strcmp(at, dir) != 0 || strlen(type) >= sizeof(fstype))
                        continue;
                strcpy(fstype, type);
        }
        free(text);
        if (strcmp(fstype, "xfs") != 0 && strcmp(fstype, "ext2fs") != 0)
                die("/dev/%s: a root is XFS or ext2, not %s", part,
                    fstype[0] != '\0' ? fstype : "this");
}

/* Mount the partition dev, and work there. */
void
newroot_open(const char *dev)
{
        struct stat st, root;
        char *node;
        size_t n;

        if (geteuid() != 0)
                die("must be the superuser");
        if (strncmp(dev, "/dev/", 5) == 0)
                dev += 5;
        n = strlen(dev);
        while (n > 0 && dev[n - 1] >= '0' && dev[n - 1] <= '9')
                n--;
        if (n < 2 || n == strlen(dev) || dev[n - 1] != 'p' ||
            strchr(dev, '/') != NULL)
                die("%s: not a partition of a disk (vd1p2, say)", dev);
        part = xstrdup(dev);
        disk = xstrdup(dev);
        disk[n - 1] = '\0';
        node = path_of("/dev", part);
        if (stat(node, &st) == -1)
                die("%s: %s", node, strerror(errno));
        if (!S_ISBLK(st.st_mode) && !S_ISCHR(st.st_mode))
                die("%s: not a disk's partition", node);
        if (mkdtemp(mnt) == NULL)
                die("%s: %s", mnt, strerror(errno));
        if (!run_prog("/sbin/mount", node, mnt)) {
                (void)rmdir(mnt);
                die("%s: not mounted: it needs a file system (XFS or "
                    "ext2) first", node);
        }
        /* die() leaves by exit; this is the last to run. */
        atexit(close_root);
        if (stat(mnt, &st) == -1 || stat("/", &root) == -1)
                die("%s: %s", mnt, strerror(errno));
        if (st.st_dev == root.st_dev)
                die("%s: not mounted", node);
        type_of(mnt);
        if (chdir(mnt) == -1)
                die("%s: %s", mnt, strerror(errno));
        if (access(".", W_OK) == -1)
                die("%s: %s", node, strerror(errno));
        other_root = 1;
        free(node);
}

/*
 * The number of the disk's EFI system partition, or 0: the first in its
 * GUID partition table, read from the sector after the protective MBR.
 */
static unsigned
find_esp(void)
{
        uint8_t hdr[4096], *table;
        uint64_t lba;
        uint32_t count, size, i;
        unsigned found = 0;
        struct stat st;
        size_t sec;
        char *node = path_of("/dev", disk);
        int fd;

        if ((fd = open(node, O_RDONLY | O_CLOEXEC)) == -1 ||
            fstat(fd, &st) == -1)
                die("%s: %s", node, strerror(errno));
        sec = st.st_blksize >= 512 && st.st_blksize <= 4096 ?
            (size_t)st.st_blksize : 512;
        if (pread(fd, hdr, sec, (off_t)sec) != (ssize_t)sec ||
            memcmp(hdr, "EFI PART", 8) != 0) {
                close(fd);
                free(node);
                return 0;
        }
        lba = le64(hdr + 72);
        count = le32(hdr + 80);
        size = le32(hdr + 84);
        if (count > GPT_MAX || size < 128 || size > 4096 ||
            lba > INT64_MAX / sec)
                die("%s: its partition table is not understood", node);
        table = xmalloc((size_t)count * size);
        if (pread(fd, table, (size_t)count * size, (off_t)(lba * sec)) !=
            (ssize_t)((size_t)count * size))
                die("%s: its partition table cannot be read", node);
        for (i = 0; i < count && found == 0; i++)
                if (memcmp(table + (size_t)i * size, esp_type, 16) == 0)
                        found = i + 1;
        free(table);
        close(fd);
        free(node);
        return found;
}

/* from, in the root, to the ESP's path to, by a rename. */
static void
put_on_esp(const char *from, const char *to)
{
        char *tmp = xmalloc(strlen(to) + 5);

        sprintf(tmp, "%s.new", to);
        make_parents(to);
        if (copy_file(from, tmp, 0644) == -1 || rename(tmp, to) == -1)
                die("/%s: %s", to, strerror(errno));
        free(tmp);
}

/* The kernel and the loader, to the ESP numbered esp, and a menu. */
static void
kernel_to_esp(unsigned esp)
{
        char node[64], menu[256], *at;

        if (esp == 0) {
                warn_("/dev/%s has no EFI system partition: the kernel is "
                    "in /stand only", disk);
                return;
        }
        snprintf(node, sizeof(node), "/dev/%sp%u", disk, esp);
        if (mkdir(EFI, 0755) == -1 && errno != EEXIST)
                die("/%s: %s", EFI, strerror(errno));
        at = path_of(mnt, EFI);
        if (!run_prog("/sbin/mount", node, at))
                die("%s: not mounted: an EFI system partition needs a FAT "
                    "file system", node);
        esp_mounted = 1;
        free(at);
        put_on_esp("stand/belka", EFI "/boot/belka");
        if (access("stand/BOOTX64.EFI", F_OK) == 0)
                put_on_esp("stand/BOOTX64.EFI", EFI "/EFI/BOOT/BOOTX64.EFI");
        if (access(MENU, F_OK) == 0)
                note("kernel: on %s, whose menu stays as it was", node);
        else {
                snprintf(menu, sizeof(menu), "timeout: 3\n\n/Belka\n"
                    "    protocol: limine\n    path: boot():/boot/belka\n"
                    "    cmdline: root=%s\n", part);
                make_parents(MENU);
                write_file(MENU, menu, strlen(menu));
                note("kernel: on %s, started as root=%s", node, part);
        }
        umount_esp();
}

/* A new world's vfstab: this root, and the ESP numbered esp. */
static void
write_vfstab(unsigned esp)
{
        char *text = read_file(VFSTAB, 65536, NULL), *line, *next, *copy;
        const char *w[3];
        size_t len, cap, n;
        char *out, esp_line[96];
        int i, have_esp = 0;

        if (text == NULL)
                die("/%s: %s", VFSTAB, strerror(errno));
        esp_line[0] = '\0';
        if (esp != 0)
                snprintf(esp_line, sizeof(esp_line),
                    "/dev/%sp%u\t-\t/stand/efi\tdosfs\t-\tno\t-\n", disk, esp);
        cap = strlen(text) + 2 * sizeof(esp_line) + 128;
        out = xmalloc(cap);
        len = 0;
        for (line = text; line != NULL && *line != '\0'; line = next) {
                if ((next = strchr(line, '\n')) != NULL)
                        *next++ = '\0';
                copy = xstrdup(line);
                w[0] = strtok(copy, " \t");
                for (i = 1; i < 3; i++)
                        w[i] = w[i - 1] != NULL ? strtok(NULL, " \t") : NULL;
                if (line[0] == '#' || w[2] == NULL)
                        n = (size_t)snprintf(out + len, cap - len, "%s\n",
                            line);
                else if (strcmp(w[2], "/") == 0)
                        n = (size_t)snprintf(out + len, cap - len,
                            "/dev/%s\t-\t/\t%s\t-\tno\t-\n", part, fstype);
                else if (strcmp(w[2], "/stand/efi") == 0) {
                        have_esp = 1;
                        n = (size_t)snprintf(out + len, cap - len, "%s",
                            esp_line);
                } else
                        n = (size_t)snprintf(out + len, cap - len, "%s\n",
                            line);
                free(copy);
                if (n >= cap - len)
                        die("/%s: too long", VFSTAB);
                len += n;
        }
        if (!have_esp && esp_line[0] != '\0') {
                n = (size_t)snprintf(out + len, cap - len, "%s", esp_line);
                if (n >= cap - len)
                        die("/%s: too long", VFSTAB);
                len += n;
        }
        write_file(VFSTAB, out, len);
        note("/%s: the root is /dev/%s (%s)", VFSTAB, part, fstype);
        free(out);
        free(text);
}

/* After a change from before to after: what makes the root boot. */
void
newroot_boot(const struct sets *before, const struct sets *after)
{
        const struct manifest *k = sets_find(after, "kernel");
        int new_kernel = k != NULL && sets_find(before, "kernel") != k;
        int new_world = sets_find(after, "world") != NULL &&
            sets_find(before, "world") == NULL;
        unsigned esp;

        if (!new_kernel && !new_world)
                return;
        esp = find_esp();
        if (new_kernel)
                kernel_to_esp(esp);
        if (new_world)
                write_vfstab(esp);
}
