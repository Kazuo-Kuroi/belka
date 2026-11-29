/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * Make a FAT32 image holding the given files, for an EFI system
 * partition: the boot loader, its configuration and the kernel. Host
 * C only, so that no FAT tools are needed to build a bootable disk.
 *
 * The image has 512-byte sectors and clusters, two FATs, FSInfo in
 * sector 1 and the boot sector's backup in sector 6. Directories and
 * files each take a contiguous run of clusters, in the order given. A
 * name that fits 8.3 in capitals has a short entry alone; any other has
 * a long name, and a short one with a numeric tail. Every time is the
 * same fixed one, so the same files make the same image.
 *
 * usage: mkesp [-h hidden] image megabytes path=file ...
 *   path       where the file goes (EFI/BOOT/BOOTX64.EFI); its
 *              directories are made
 *   -h hidden  the sectors before the partition (its first sector), for
 *              the boot sector
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEC             512
#define RESERVED        32
#define NFATS           2
#define ROOTCLUS        2
#define MAXCHILD        64
#define MAXNODES        256
#define FATDATE         ((2026 - 1980) << 9 | 1 << 5 | 1)      /* 2026-01-01 */
#define FATTIME         0

struct node {
        char            name[256];
        int             isdir;
        const char      *src;           /* a file's, on the host */
        uint32_t        size;
        struct node     *parent;
        struct node     *child[MAXCHILD];
        int             nchild;
        uint32_t        first;          /* its first cluster */
        uint32_t        nclus;
};

static struct node nodes[MAXNODES];
static int nnodes;
static uint8_t *img;
static uint32_t fatsecs, datasec, totsecs, nclusters;

static void
die(const char *fmt, const char *arg)
{
        fprintf(stderr, "mkesp: ");
        fprintf(stderr, fmt, arg);
        fputc('\n', stderr);
        exit(1);
}

static void
put16(uint8_t *p, uint32_t v)
{
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
}

static void
put32(uint8_t *p, uint32_t v)
{
        put16(p, v);
        put16(p + 2, v >> 16);
}

static struct node *
newnode(struct node *parent, const char *name, int isdir)
{
        struct node *n;

        if (nnodes == MAXNODES)
                die("%s", "too many files");
        n = &nodes[nnodes++];
        snprintf(n->name, sizeof(n->name), "%s", name);
        n->isdir = isdir;
        n->parent = parent;
        if (parent != NULL) {
                if (parent->nchild == MAXCHILD)
                        die("%s: too many entries", parent->name);
                parent->child[parent->nchild++] = n;
        }
        return n;
}

/* The child of dir named name, made if it is not there. */
static struct node *
lookup(struct node *dir, const char *name, int isdir)
{
        for (int i = 0; i < dir->nchild; i++)
                if (strcmp(dir->child[i]->name, name) == 0)
                        return dir->child[i];
        return newnode(dir, name, isdir);
}

/* Whether name fits 8.3 in capitals as it is. */
static int
fits83(const char *name)
{
        const char *dot = strchr(name, '.');
        size_t b = dot != NULL ? (size_t)(dot - name) : strlen(name);
        size_t e = dot != NULL ? strlen(dot + 1) : 0;

        if (b == 0 || b > 8 || e > 3 || (dot != NULL && e == 0) ||
            (dot != NULL && strchr(dot + 1, '.') != NULL))
                return 0;
        for (const char *p = name; *p != '\0'; p++)
                if (*p != '.' && !((*p >= 'A' && *p <= 'Z') ||
                    (*p >= '0' && *p <= '9') || *p == '_' || *p == '-'))
                        return 0;
        return 1;
}

/* The entries a name takes: its long name's, and its short one. */
static uint32_t
nentries(const char *name)
{
        return fits83(name) ? 1 : 1 + (uint32_t)(strlen(name) + 12) / 13;
}

/* The 11-byte short name: as it is, or a basis with tail ~n. */
static void
shortname(const char *name, int n, uint8_t out[11])
{
        const char *dot = strrchr(name, '.');
        size_t b = 0, e = 0;
        char tail[8];

        memset(out, ' ', 11);
        for (const char *p = name; *p != '\0' && p != dot && b < 8; p++) {
                int c = (unsigned char)*p;

                if (c == '.' || c == ' ')
                        continue;
                if (c >= 'a' && c <= 'z')
                        c -= 'a' - 'A';
                if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '-'))
                        c = '_';
                out[b++] = (uint8_t)c;
        }
        if (dot != NULL)
                for (const char *p = dot + 1; *p != '\0' && e < 3; p++) {
                        int c = (unsigned char)*p;

                        if (c >= 'a' && c <= 'z')
                                c -= 'a' - 'A';
                        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
                                c = '_';
                        out[8 + e++] = (uint8_t)c;
                }
        if (n > 0) {
                int tl = snprintf(tail, sizeof(tail), "~%d", n);
                size_t keep = b < (size_t)(8 - tl) ? b : (size_t)(8 - tl);

                memcpy(out + keep, tail, (size_t)tl);
                for (size_t i = keep + (size_t)tl; i < 8; i++)
                        out[i] = ' ';
        }
}

static uint8_t
checksum(const uint8_t name[11])
{
        uint8_t sum = 0;

        for (int i = 0; i < 11; i++)
                sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + name[i]);
        return sum;
}

static uint8_t *
cluster(uint32_t cl)
{
        return img + ((size_t)datasec + (cl - ROOTCLUS)) * SEC;
}

/* A short entry at e. */
static void
dirent(uint8_t *e, const uint8_t name[11], int isdir, uint32_t first,
    uint32_t size)
{
        memcpy(e, name, 11);
        e[11] = isdir ? 0x10 : 0x20;
        put16(e + 14, FATTIME);
        put16(e + 16, FATDATE);
        put16(e + 18, FATDATE);
        put16(e + 20, first >> 16);
        put16(e + 22, FATTIME);
        put16(e + 24, FATDATE);
        put16(e + 26, first & 0xffff);
        put32(e + 28, isdir ? 0 : size);
}

/* A directory's entries, into its clusters. */
static void
writedir(struct node *d)
{
        uint8_t *p = cluster(d->first);
        int tails = 0;

        if (d->parent != NULL) {
                uint8_t dot[11], dotdot[11];
                uint32_t up = d->parent->parent == NULL ? 0 : d->parent->first;

                memset(dot, ' ', 11);
                dot[0] = '.';
                memcpy(dotdot, dot, 11);
                dotdot[1] = '.';
                dirent(p, dot, 1, d->first, 0);
                dirent(p + 32, dotdot, 1, up, 0);
                p += 64;
        } else {
                /* The volume label, as mkfs.fat writes it. */
                memcpy(p, "BELKA      ", 11);
                p[11] = 0x08;
                put16(p + 22, FATTIME);
                put16(p + 24, FATDATE);
                p += 32;
        }
        for (int i = 0; i < d->nchild; i++) {
                struct node *c = d->child[i];
                uint8_t sn[11];
                uint32_t nl = nentries(c->name) - 1;
                size_t len = strlen(c->name);

                shortname(c->name, nl > 0 ? ++tails : 0, sn);
                for (uint32_t k = 0; k < nl; k++) {
                        uint32_t ord = nl - k;
                        uint8_t *e = p;

                        memset(e, 0, 32);
                        e[0] = (uint8_t)(ord | (k == 0 ? 0x40 : 0));
                        e[11] = 0x0f;
                        e[13] = checksum(sn);
                        for (int j = 0; j < 13; j++) {
                                size_t idx = (ord - 1) * 13 + (size_t)j;
                                uint16_t u = idx < len ?
                                    (uint8_t)c->name[idx] : idx == len ?
                                    0 : 0xffff;
                                static const int off[13] = { 1, 3, 5, 7, 9,
                                    14, 16, 18, 20, 22, 24, 28, 30 };

                                put16(e + off[j], u);
                        }
                        p += 32;
                }
                dirent(p, sn, c->isdir, c->nclus == 0 ? 0 : c->first,
                    c->size);
                p += 32;
        }
}

static void
setfat(uint32_t cl, uint32_t v)
{
        for (int f = 0; f < NFATS; f++)
                put32(img + ((size_t)RESERVED + (size_t)f * fatsecs) * SEC +
                    (size_t)cl * 4, v);
}

int
main(int argc, char **argv)
{
        uint32_t hidden = 0, mb, used, next;
        struct node *root;
        const char *out;
        FILE *fp;
        uint8_t *bs;
        int i = 1;

        if (argc > 2 && strcmp(argv[1], "-h") == 0) {
                hidden = (uint32_t)strtoul(argv[2], NULL, 0);
                i = 3;
        }
        if (argc - i < 2) {
                fprintf(stderr, "usage: mkesp [-h hidden] image megabytes "
                    "path=file ...\n");
                return 1;
        }
        out = argv[i++];
        mb = (uint32_t)strtoul(argv[i++], NULL, 0);
        totsecs = mb * 2048;
        /* FAT32 needs 65525 clusters at least: 33 MB of 512-byte ones. */
        if (mb < 34 || mb > 2048)
                die("%s: from 34 to 2048 megabytes", argv[i - 1]);

        root = newnode(NULL, "", 1);
        for (; i < argc; i++) {
                char *eq = strchr(argv[i], '='), *path, *tok, *save = NULL;
                struct node *d = root, *f;
                long size;

                if (eq == NULL)
                        die("%s: not path=file", argv[i]);
                *eq = '\0';
                path = argv[i];
                for (tok = strtok_r(path, "/", &save); tok != NULL;) {
                        char *nexttok = strtok_r(NULL, "/", &save);

                        if (nexttok == NULL)
                                break;
                        d = lookup(d, tok, 1);
                        tok = nexttok;
                }
                if (tok == NULL)
                        die("%s: no file name", argv[i]);
                f = lookup(d, tok, 0);
                f->src = eq + 1;
                if ((fp = fopen(f->src, "rb")) == NULL)
                        die("%s: cannot open", f->src);
                fseek(fp, 0, SEEK_END);
                size = ftell(fp);
                fclose(fp);
                if (size < 0 || size > 0x7fffffffL)
                        die("%s: too large", f->src);
                f->size = (uint32_t)size;
        }

        /* The layout: FATs sized for the clusters that remain after them. */
        fatsecs = 1;
        for (;;) {
                datasec = RESERVED + NFATS * fatsecs;
                nclusters = totsecs - datasec;
                if ((nclusters + 2) * 4 <= fatsecs * SEC)
                        break;
                fatsecs++;
        }
        if (nclusters < 65525)
                die("%s", "too small for FAT32");

        /* Clusters: each directory, then each file, in a run of its own. */
        next = ROOTCLUS;
        for (int n = 0; n < nnodes; n++) {
                struct node *x = &nodes[n];
                uint32_t bytes;

                if (x->isdir) {
                        uint32_t ents = x->parent != NULL ? 2 : 1;

                        for (int c = 0; c < x->nchild; c++)
                                ents += nentries(x->child[c]->name);
                        bytes = ents * 32;
                } else {
                        bytes = x->size;
                }
                x->nclus = (bytes + SEC - 1) / SEC;
                if (x->isdir && x->nclus == 0)
                        x->nclus = 1;
                x->first = x->nclus == 0 ? 0 : next;
                next += x->nclus;
        }
        used = next - ROOTCLUS;
        if (used > nclusters)
                die("%s", "the files do not fit");

        if ((img = calloc(totsecs, SEC)) == NULL)
                die("%s", "out of memory");
        /* The boot sector, its backup, and FSInfo and its backup. */
        bs = img;
        bs[0] = 0xeb;
        bs[1] = 0x58;
        bs[2] = 0x90;
        memcpy(bs + 3, "BELKA   ", 8);
        put16(bs + 11, SEC);
        bs[13] = 1;
        put16(bs + 14, RESERVED);
        bs[16] = NFATS;
        bs[21] = 0xf8;
        put16(bs + 24, 63);
        put16(bs + 26, 255);
        put32(bs + 28, hidden);
        put32(bs + 32, totsecs);
        put32(bs + 36, fatsecs);
        put32(bs + 44, ROOTCLUS);
        put16(bs + 48, 1);
        put16(bs + 50, 6);
        bs[64] = 0x80;
        bs[66] = 0x29;
        put32(bs + 67, 0x12345678);
        memcpy(bs + 71, "BELKA      ", 11);
        memcpy(bs + 82, "FAT32   ", 8);
        bs[510] = 0x55;
        bs[511] = 0xaa;
        {
                uint8_t *fsi = img + SEC;

                put32(fsi, 0x41615252);
                put32(fsi + 484, 0x61417272);
                put32(fsi + 488, nclusters - used);
                put32(fsi + 492, next);
                put32(fsi + 508, 0xaa550000);
        }
        memcpy(img + 6 * SEC, img, SEC);
        memcpy(img + 7 * SEC, img + SEC, SEC);

        /* The FATs: the two reserved entries, then each run's chain. */
        setfat(0, 0x0ffffff8);
        setfat(1, 0x0fffffff);
        for (int n = 0; n < nnodes; n++) {
                struct node *x = &nodes[n];

                for (uint32_t k = 0; k < x->nclus; k++)
                        setfat(x->first + k, k + 1 == x->nclus ? 0x0fffffff :
                            x->first + k + 1);
        }

        /* Directories and data. */
        for (int n = 0; n < nnodes; n++) {
                struct node *x = &nodes[n];

                if (x->isdir) {
                        writedir(x);
                } else if (x->size > 0) {
                        if ((fp = fopen(x->src, "rb")) == NULL ||
                            fread(cluster(x->first), 1, x->size, fp) !=
                            x->size)
                                die("%s: cannot read", x->src);
                        fclose(fp);
                }
        }

        if ((fp = fopen(out, "wb")) == NULL ||
            fwrite(img, SEC, totsecs, fp) != totsecs || fclose(fp) != 0)
                die("%s: cannot write", out);
        return 0;
}
