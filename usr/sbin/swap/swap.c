/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * swap: the swap devices, through swapctl(2), as System V has it.
 *
 *   swap -a name [low [length]]   swap on the disk name, from 512-byte
 *                                 block low for length blocks (the
 *                                 rest of the disk if not given)
 *   swap -d name [low]            no more swap there
 *   swap -l                       each device: its path, device
 *                                 number, first block, blocks, and
 *                                 blocks free
 *   swap -s                       the totals, in kilobytes
 */

#define _XOPEN_SOURCE 600

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/swap.h>

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX        1024
#endif

#define BLOCKS_PER_PAGE(pagesize)       ((pagesize) / 512)

static const char *prog = "swap";

static void
usage(void)
{
        fprintf(stderr, "usage: %s -a name [low [length]]\n"
            "       %s -d name [low]\n"
            "       %s -l\n"
            "       %s -s\n", prog, prog, prog, prog);
        exit(2);
}

static off_t
blocks(const char *s)
{
        char *end;
        long long v;

        errno = 0;
        v = strtoll(s, &end, 10);
        if (errno != 0 || *end != '\0' || v < 0) {
                fprintf(stderr, "%s: %s: not a number of blocks\n", prog, s);
                exit(2);
        }
        return (off_t)v;
}

static int
add_or_delete(int cmd, int argc, char **argv)
{
        struct swapres sr;

        if (argc < 1 || argc > (cmd == SC_ADD ? 3 : 2))
                usage();
        sr.sr_name = argv[0];
        sr.sr_start = argc > 1 ? blocks(argv[1]) : 0;
        sr.sr_length = argc > 2 ? blocks(argv[2]) : 0;
        if (swapctl(cmd, &sr) < 0) {
                fprintf(stderr, "%s: %s: %s\n", prog, argv[0],
                    errno == EBUSY && cmd == SC_REMOVE ?
                    "pages are out on it" : strerror(errno));
                return 1;
        }
        return 0;
}

static int
list(void)
{
        long pagesize = sysconf(_SC_PAGESIZE);
        struct swaptable *st;
        char *paths;
        int n, got;

        if ((n = swapctl(SC_GETNSWP, NULL)) < 0) {
                fprintf(stderr, "%s: %s\n", prog, strerror(errno));
                return 1;
        }
        if (n == 0) {
                fprintf(stderr, "%s: no swap devices configured\n", prog);
                return 0;
        }
        st = malloc(sizeof(*st) + (size_t)n * sizeof(st->swt_ent[0]));
        paths = malloc((size_t)n * PATH_MAX);
        if (st == NULL || paths == NULL) {
                fprintf(stderr, "%s: out of memory\n", prog);
                return 1;
        }
        st->swt_n = n;
        for (int i = 0; i < n; i++)
                st->swt_ent[i].ste_path = paths + (size_t)i * PATH_MAX;
        if ((got = swapctl(SC_LIST, st)) < 0) {
                fprintf(stderr, "%s: %s\n", prog, strerror(errno));
                return 1;
        }
        printf("%-20s %7s %8s %8s %8s\n", "path", "dev", "swaplo", "blocks",
            "free");
        for (int i = 0; i < got; i++) {
                const struct swapent *se = &st->swt_ent[i];
                struct stat sb;
                char dev[32] = "-";

                if (stat(se->ste_path, &sb) == 0)
                        snprintf(dev, sizeof(dev), "%u,%u",
                            (unsigned int)(sb.st_rdev >> 32),
                            (unsigned int)(sb.st_rdev & 0xffffffffu));
                printf("%-20s %7s %8lld %8ld %8ld\n", se->ste_path, dev,
                    (long long)se->ste_start,
                    se->ste_pages * BLOCKS_PER_PAGE(pagesize),
                    se->ste_free * BLOCKS_PER_PAGE(pagesize));
        }
        free(paths);
        free(st);
        return 0;
}

static int
summary(void)
{
        unsigned long kb = (unsigned long)sysconf(_SC_PAGESIZE) / 1024;
        struct swapusage su;

        if (swapctl(SC_GETUSAGE, &su) < 0) {
                fprintf(stderr, "%s: %s\n", prog, strerror(errno));
                return 1;
        }
        printf("total: %luk bytes allocated + %luk reserved = %luk used, "
            "%luk available\n", su.stu_allocated * kb,
            (su.stu_used - su.stu_allocated) * kb, su.stu_used * kb,
            (su.stu_max - su.stu_used) * kb);
        return 0;
}

int
main(int argc, char **argv)
{
        int c;

        if ((c = getopt(argc, argv, "adls")) == -1)
                usage();
        argc -= optind;
        argv += optind;
        switch (c) {
        case 'a':
                return add_or_delete(SC_ADD, argc, argv);
        case 'd':
                return add_or_delete(SC_REMOVE, argc, argv);
        case 'l':
                if (argc != 0)
                        usage();
                return list();
        case 's':
                if (argc != 0)
                        usage();
                return summary();
        default:
                usage();
        }
        return 2;
}
