/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/*
 * nproc [--all] [--ignore=n]: the number of processors a program may
 * use, for scripts sizing their parallel work (xbps-src's make jobs).
 *
 * That is the processors running, as sysconf gives them; Belka has no
 * processor sets or affinity masks to narrow it. OMP_NUM_THREADS, when
 * its first entry is a positive number, is taken instead, and
 * OMP_THREAD_LIMIT, when positive, caps the result. --all gives the
 * processors the system has, running or not, and ignores both
 * variables. --ignore=n takes n away. The answer is never below 1.
 */

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
usage(void)
{
        fprintf(stderr, "usage: nproc [--all] [--ignore=n]\n");
        exit(2);
}

/*
 * The number s is, or 0 if it is not one (or is 0); one too large is
 * ULONG_MAX. With stop given, the number may also be followed by any
 * character in it.
 */
static unsigned long
count(const char *s, const char *stop)
{
        unsigned long n;
        char *end;

        if (s == NULL || *s < '0' || *s > '9')
                return 0;
        errno = 0;
        n = strtoul(s, &end, 10);
        if (errno != 0)
                n = ULONG_MAX;
        if (*end != '\0' && (stop == NULL || strchr(stop, *end) == NULL))
                return 0;
        return n;
}

static unsigned long
processors(int name)
{
        long n = sysconf(name);

        return n < 1 ? 1 : (unsigned long)n;
}

int
main(int argc, char **argv)
{
        static const struct option opts[] = {
                { "all", no_argument, NULL, 'a' },
                { "ignore", required_argument, NULL, 'i' },
                { NULL, 0, NULL, 0 }
        };
        unsigned long n, ignore = 0, limit;
        const char *e;
        int all = 0, c;

        while ((c = getopt_long(argc, argv, "", opts, NULL)) != -1) {
                switch (c) {
                case 'a':
                        all = 1;
                        break;
                case 'i':
                        if (optarg[0] == '\0' ||
                            optarg[strspn(optarg, "0123456789")] != '\0') {
                                fprintf(stderr,
                                    "nproc: %s: not a number\n", optarg);
                                return 2;
                        }
                        ignore = count(optarg, NULL);
                        break;
                default:
                        usage();
                }
        }
        if (optind != argc)
                usage();

        if (all)
                n = processors(_SC_NPROCESSORS_CONF);
        else {
                /* OMP_NUM_THREADS is a list; its first entry counts. */
                if ((e = getenv("OMP_NUM_THREADS")) != NULL)
                        e += strspn(e, " \t");
                if ((n = count(e, ", \t")) == 0)
                        n = processors(_SC_NPROCESSORS_ONLN);
                limit = count(getenv("OMP_THREAD_LIMIT"), NULL);
                if (limit != 0 && n > limit)
                        n = limit;
        }
        n = n > ignore ? n - ignore : 1;
        printf("%lu\n", n);
        if (fflush(stdout) != 0 || ferror(stdout)) {
                perror("nproc: standard output");
                return 1;
        }
        return 0;
}
