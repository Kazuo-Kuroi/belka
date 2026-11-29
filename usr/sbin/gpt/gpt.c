/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * gpt: a disk's GUID partition table, as the UEFI specification lays it
 * out.
 *
 *   gpt show disk
 *   gpt create [-f] disk        a new, empty table (-f: over one there)
 *   gpt add -t type [-l label] [-b start] [-s size] [-i index] disk
 *   gpt remove -i index disk
 *
 * disk is a disk's node (/dev/nvd0, or nvd0) or an image file. A type is
 * efi, linux (ext2), swap, basic (FAT data) or bios. start is a sector;
 * size is in sectors, or with K, M, G or T in bytes. A new partition
 * goes where it is put, or at the first free MB, and takes what is
 * free from its start unless given a size. The table has 128 entries,
 * its primary copy after the protective MBR and its backup at the
 * disk's end; both are written each time, and read from whichever is
 * good. The kernel reads partitions at boot, so a changed table is
 * seen at the next boot (or when the disk is plugged in again).
 *
 * The sector size is the disk's (its node's st_blksize, as Belka gives
 * it), or 512 for a file.
 */

#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define NENTRIES        128
#define ENTSIZE         128
#define ARRAYBYTES      (NENTRIES * ENTSIZE)
#define ALIGN_BYTES     (1024 * 1024)   /* partitions start on a MB */

static const struct {
        const char      *name;
        uint8_t         guid[16];       /* as on disk */
} types[] = {
        { "efi", { 0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11, 0xba, 0x4b,
            0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b } },
        { "bios", { 0x48, 0x61, 0x68, 0x21, 0x49, 0x64, 0x6f, 0x6e, 0x74,
            0x4e, 0x65, 0x65, 0x64, 0x45, 0x46, 0x49 } },
        { "linux", { 0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84, 0x72, 0x47, 0x8e,
            0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4 } },
        { "swap", { 0x6d, 0xfd, 0x57, 0x06, 0xab, 0xa4, 0xc4, 0x43, 0x84,
            0xe5, 0x09, 0x33, 0xc8, 0x4b, 0x4f, 0x4f } },
        { "basic", { 0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44, 0x87,
            0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7 } },
};
#define NTYPES  (sizeof(types) / sizeof(types[0]))

static const char *prog = "gpt";

/* The disk, and the table read from it. */
static int fd = -1;
static const char *dname;
static uint32_t ss;                     /* sector size */
static uint64_t nsec;                   /* sectors */
static uint64_t first, lastusable;      /* the usable range */
static uint32_t arraysecs;
static uint8_t diskguid[16];
static uint8_t array[ARRAYBYTES];

static void
die(const char *msg)
{
        fprintf(stderr, "%s: %s: %s\n", prog, dname, msg);
        exit(1);
}

static void
usage(void)
{
        fprintf(stderr, "usage: %s show disk\n"
            "       %s create [-f] disk\n"
            "       %s add -t type [-l label] [-b start] [-s size] "
            "[-i index] disk\n"
            "       %s remove -i index disk\n", prog, prog, prog, prog);
        exit(2);
}

static uint32_t
crc32(const uint8_t *p, size_t len)
{
        uint32_t crc = 0xffffffffu;

        while (len-- > 0) {
                crc ^= *p++;
                for (int k = 0; k < 8; k++)
                        crc = (crc & 1) != 0 ? 0xedb88320u ^ (crc >> 1) :
                            crc >> 1;
        }
        return ~crc;
}

static uint32_t
get32(const uint8_t *p)
{
        return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
            (uint32_t)p[3] << 24;
}

static uint64_t
get64(const uint8_t *p)
{
        return get32(p) | (uint64_t)get32(p + 4) << 32;
}

static void
put32(uint8_t *p, uint32_t v)
{
        for (int i = 0; i < 4; i++)
                p[i] = (uint8_t)(v >> (8 * i));
}

static void
put64(uint8_t *p, uint64_t v)
{
        put32(p, (uint32_t)v);
        put32(p + 4, (uint32_t)(v >> 32));
}

static void
rd(uint64_t lba, void *buf, size_t nbytes)
{
        if (pread(fd, buf, nbytes, (off_t)(lba * ss)) != (ssize_t)nbytes)
                die("cannot read");
}

static void
wr(uint64_t lba, const void *buf, size_t nbytes)
{
        if (pwrite(fd, buf, nbytes, (off_t)(lba * ss)) != (ssize_t)nbytes) {
                if (errno == EBUSY)
                        die("it, or a part of it, is mounted");
                die(strerror(errno));
        }
}

/* A random version 4 GUID. */
static void
newguid(uint8_t *g)
{
        int r = open("/dev/urandom", O_RDONLY);

        if (r < 0 || read(r, g, 16) != 16) {
                fprintf(stderr, "%s: /dev/urandom: %s\n", prog,
                    strerror(errno));
                exit(1);
        }
        close(r);
        g[7] = (uint8_t)((g[7] & 0x0f) | 0x40);
        g[8] = (uint8_t)((g[8] & 0x3f) | 0x80);
}

/* The disk opened, its size and sector size found. */
static void
opendisk(const char *name, int writing)
{
        static char path[64];
        struct stat st;

        if (strchr(name, '/') == NULL && strlen(name) < 32) {
                snprintf(path, sizeof(path), "/dev/%s", name);
                name = path;
        }
        dname = name;
        if ((fd = open(name, writing ? O_RDWR : O_RDONLY)) < 0 ||
            fstat(fd, &st) < 0)
                die(strerror(errno));
        ss = S_ISBLK(st.st_mode) ? (uint32_t)st.st_blksize : 512;
        if (ss < 512 || ss > 4096 || (ss & (ss - 1)) != 0)
                die("an odd sector size");
        nsec = (uint64_t)st.st_size / ss;
        arraysecs = (ARRAYBYTES + ss - 1) / ss;
        first = 2 + arraysecs;
        if (nsec < 2 * first + 1)
                die("too small for a GUID partition table");
        lastusable = nsec - 2 - arraysecs;
}

/* A header at lba that checks, and its entries; 0, or -1. */
static int
readcopy(uint64_t lba)
{
        uint8_t *h = calloc(1, ss);
        uint32_t crc, hsize;
        int ok = 0;

        rd(lba, h, ss);
        hsize = get32(h + 12);
        if (memcmp(h, "EFI PART", 8) == 0 && hsize >= 92 && hsize <= ss &&
            get64(h + 24) == lba && get32(h + 80) == NENTRIES &&
            get32(h + 84) == ENTSIZE) {
                crc = get32(h + 16);
                put32(h + 16, 0);
                if (crc32(h, hsize) == crc) {
                        rd(get64(h + 72), array, ARRAYBYTES);
                        if (crc32(array, ARRAYBYTES) == get32(h + 88)) {
                                memcpy(diskguid, h + 56, 16);
                                ok = 1;
                        }
                }
        }
        free(h);
        return ok ? 0 : -1;
}

/* The table, from the primary copy or else the backup; 0, or -1. */
static int
readtable(void)
{
        if (readcopy(1) == 0)
                return 0;
        if (readcopy(nsec - 1) == 0) {
                fprintf(stderr, "%s: %s: the primary table is damaged; "
                    "using the backup\n", prog, dname);
                return 0;
        }
        return -1;
}

static void
header(uint8_t *h, uint64_t my, uint64_t alt, uint64_t entlba)
{
        memset(h, 0, ss);
        memcpy(h, "EFI PART", 8);
        put32(h + 8, 0x00010000);
        put32(h + 12, 92);
        put64(h + 24, my);
        put64(h + 32, alt);
        put64(h + 40, first);
        put64(h + 48, lastusable);
        memcpy(h + 56, diskguid, 16);
        put64(h + 72, entlba);
        put32(h + 80, NENTRIES);
        put32(h + 84, ENTSIZE);
        put32(h + 88, crc32(array, ARRAYBYTES));
        put32(h + 16, crc32(h, 92));
}

/* Both copies of the table written, and the protective MBR. */
static void
writetable(void)
{
        uint8_t *buf = calloc(1, (size_t)arraysecs * ss > ss ?
            (size_t)arraysecs * ss : ss);
        uint64_t last = nsec - 1;

        memset(buf, 0, ss);
        buf[446 + 2] = 0x02;                    /* CHS 0/0/2 */
        buf[446 + 4] = 0xee;
        buf[446 + 5] = buf[446 + 6] = buf[446 + 7] = 0xff;
        put32(buf + 446 + 8, 1);
        put32(buf + 446 + 12, last > 0xffffffffu ? 0xffffffffu :
            (uint32_t)last);
        buf[510] = 0x55;
        buf[511] = 0xaa;
        wr(0, buf, ss);
        memset(buf, 0, (size_t)arraysecs * ss);
        memcpy(buf, array, ARRAYBYTES);
        wr(2, buf, (size_t)arraysecs * ss);
        wr(last - arraysecs, buf, (size_t)arraysecs * ss);
        header(buf, 1, last, 2);
        wr(1, buf, ss);
        header(buf, last, 1, last - arraysecs);
        wr(last, buf, ss);
        if (fsync(fd) != 0)
                die(strerror(errno));
        free(buf);
}

static int
unused(const uint8_t *e)
{
        static const uint8_t zero[16];

        return memcmp(e, zero, 16) == 0;
}

static const char *
typename(const uint8_t *g)
{
        for (size_t k = 0; k < NTYPES; k++)
                if (memcmp(types[k].guid, g, 16) == 0)
                        return types[k].name;
        return "other";
}

/* A GUID as text, its first three parts little-endian. */
static void
guidtext(const uint8_t *g, char *s)
{
        snprintf(s, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-"
            "%02x%02x%02x%02x%02x%02x", g[3], g[2], g[1], g[0], g[5], g[4],
            g[7], g[6], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}

static void
show(void)
{
        char gs[37];

        guidtext(diskguid, gs);
        printf("%s: %ju sectors of %u bytes (%ju MB), GUID %s\n", dname,
            (uintmax_t)nsec, ss, (uintmax_t)(nsec * ss / (1024 * 1024)), gs);
        printf("%5s %12s %12s %10s  %-6s %s\n", "index", "start", "end", "MB",
            "type", "label");
        for (int i = 0; i < NENTRIES; i++) {
                const uint8_t *e = array + i * ENTSIZE;
                uint64_t s = get64(e + 32), t = get64(e + 40);
                char label[37];
                int n = 0;

                if (unused(e))
                        continue;
                for (int c = 0; c < 36; c++) {
                        uint16_t u = (uint16_t)(e[56 + 2 * c] |
                            e[57 + 2 * c] << 8);

                        if (u == 0)
                                break;
                        label[n++] = u < 0x80 ? (char)u : '?';
                }
                label[n] = '\0';
                printf("%5d %12ju %12ju %10ju  %-6s %s\n", i + 1,
                    (uintmax_t)s, (uintmax_t)t,
                    (uintmax_t)((t - s + 1) * ss / (1024 * 1024)),
                    typename(e), label);
        }
}

/* Whether [s, t] meets a partition in use. */
static int
overlaps(uint64_t s, uint64_t t)
{
        for (int i = 0; i < NENTRIES; i++) {
                const uint8_t *e = array + i * ENTSIZE;

                if (!unused(e) && s <= get64(e + 40) && get64(e + 32) <= t)
                        return 1;
        }
        return 0;
}

/* The first sector from s on that no partition holds, or 0. */
static uint64_t
nextfree(uint64_t s)
{
        for (int moved = 1; moved;) {
                moved = 0;
                for (int i = 0; i < NENTRIES; i++) {
                        const uint8_t *e = array + i * ENTSIZE;

                        if (!unused(e) && get64(e + 32) <= s &&
                            s <= get64(e + 40)) {
                                s = get64(e + 40) + 1;
                                moved = 1;
                        }
                }
        }
        return s <= lastusable ? s : 0;
}

/* The last free sector of the run that starts at s. */
static uint64_t
freeend(uint64_t s)
{
        uint64_t t = lastusable;

        for (int i = 0; i < NENTRIES; i++) {
                const uint8_t *e = array + i * ENTSIZE;

                if (!unused(e) && get64(e + 32) > s && get64(e + 32) - 1 < t)
                        t = get64(e + 32) - 1;
        }
        return t;
}

/* A size: sectors, or bytes with K, M, G or T; 0 if it is not one. */
static uint64_t
parsesize(const char *arg)
{
        char *end;
        uint64_t v = strtoull(arg, &end, 10), mul = 0;

        switch (*end) {
        case '\0':
                return v;
        case 'K': case 'k':
                mul = 1024;
                break;
        case 'M': case 'm':
                mul = 1024 * 1024;
                break;
        case 'G': case 'g':
                mul = 1024ull * 1024 * 1024;
                break;
        case 'T': case 't':
                mul = 1024ull * 1024 * 1024 * 1024;
                break;
        default:
                return 0;
        }
        if (end[1] != '\0')
                return 0;
        return v * mul / ss;
}

static int
cmd_add(int argc, char **argv)
{
        const char *type = NULL, *label = "", *sizearg = NULL;
        uint64_t start = 0, size = 0, align;
        int index = 0, c;
        size_t k;
        uint8_t *e;

        while ((c = getopt(argc, argv, "t:l:b:s:i:")) != -1) {
                switch (c) {
                case 't':
                        type = optarg;
                        break;
                case 'l':
                        label = optarg;
                        break;
                case 'b':
                        start = strtoull(optarg, NULL, 10);
                        break;
                case 's':
                        sizearg = optarg;
                        break;
                case 'i':
                        index = atoi(optarg);
                        break;
                default:
                        usage();
                }
        }
        if (type == NULL || optind != argc - 1)
                usage();
        for (k = 0; k < NTYPES; k++)
                if (strcmp(types[k].name, type) == 0)
                        break;
        if (k == NTYPES) {
                fprintf(stderr, "%s: %s: types are efi, linux, swap, basic "
                    "and bios\n", prog, type);
                return 2;
        }
        if (strlen(label) > 36) {
                fprintf(stderr, "%s: a label is 36 characters at most\n",
                    prog);
                return 2;
        }
        opendisk(argv[optind], 1);
        /* Its size in bytes needs the sector size, now known. */
        if (sizearg != NULL && (size = parsesize(sizearg)) == 0)
                usage();
        if (readtable() != 0)
                die("no GUID partition table (gpt create makes one)");
        if (index == 0) {
                for (index = 1; index <= NENTRIES; index++)
                        if (unused(array + (index - 1) * ENTSIZE))
                                break;
                if (index > NENTRIES)
                        die("no entry free");
        } else if (index < 1 || index > NENTRIES ||
            !unused(array + (index - 1) * ENTSIZE)) {
                die("that entry is in use, or there is none");
        }
        if (start == 0) {
                /* The first free sector on a MB from the start. */
                align = ALIGN_BYTES / ss;
                for (start = align;;) {
                        uint64_t f = nextfree(start), up;

                        if (f == 0)
                                die("no free space");
                        up = (f + align - 1) / align * align;
                        if (up == start)
                                break;
                        start = up;
                }
        }
        if (start < first || start > lastusable || overlaps(start, start))
                die("that start is not free");
        if (size == 0)
                size = freeend(start) - start + 1;
        if (start + size - 1 > lastusable || overlaps(start, start + size - 1))
                die("that much is not free there");
        e = array + (index - 1) * ENTSIZE;
        memset(e, 0, ENTSIZE);
        memcpy(e, types[k].guid, 16);
        newguid(e + 16);
        put64(e + 32, start);
        put64(e + 40, start + size - 1);
        for (size_t i = 0; label[i] != '\0'; i++)
                e[56 + 2 * i] = (uint8_t)label[i];
        writetable();
        printf("%s: partition %d: sectors %ju to %ju (%ju MB), %s\n", dname,
            index, (uintmax_t)start, (uintmax_t)(start + size - 1),
            (uintmax_t)(size * ss / (1024 * 1024)), type);
        return 0;
}

int
main(int argc, char **argv)
{
        const char *cmd;
        int c, force = 0, index = 0;

        if (argc < 2)
                usage();
        cmd = argv[1];
        argc--;
        argv++;
        if (strcmp(cmd, "add") == 0)
                return cmd_add(argc, argv);
        while ((c = getopt(argc, argv, "fi:")) != -1) {
                switch (c) {
                case 'f':
                        force = 1;
                        break;
                case 'i':
                        index = atoi(optarg);
                        break;
                default:
                        usage();
                }
        }
        if (optind != argc - 1)
                usage();
        if (strcmp(cmd, "show") == 0 && !force && index == 0) {
                opendisk(argv[optind], 0);
                if (readtable() != 0)
                        die("no GUID partition table");
                show();
                return 0;
        }
        if (strcmp(cmd, "create") == 0 && index == 0) {
                opendisk(argv[optind], 1);
                if (readtable() == 0 && !force)
                        die("it has a table already (-f to replace it)");
                memset(array, 0, sizeof(array));
                newguid(diskguid);
                writetable();
                printf("%s: a new GUID partition table\n", dname);
                return 0;
        }
        if (strcmp(cmd, "remove") == 0 && !force && index != 0) {
                opendisk(argv[optind], 1);
                if (readtable() != 0)
                        die("no GUID partition table");
                if (index < 1 || index > NENTRIES ||
                    unused(array + (index - 1) * ENTSIZE))
                        die("no such partition");
                memset(array + (index - 1) * ENTSIZE, 0, ENTSIZE);
                writetable();
                printf("%s: partition %d removed\n", dname, index);
                return 0;
        }
        usage();
        return 2;
}
