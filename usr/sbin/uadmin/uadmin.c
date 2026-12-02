/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * uadmin cmd fcn: the uadmin system call as it is, with System V's
 * numbers (<sys/uadmin.h>), for the superuser. Only A_DUMP (5) is of use
 * from here: the system panics, as a test of what it shows then. The
 * others stop it without the care reboot and halt take.
 */

#define _DEFAULT_SOURCE

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uadmin.h>

static long
number(const char *s)
{
        char *end;
        long n;

        errno = 0;
        n = strtol(s, &end, 0);
        if (errno != 0 || *s == '\0' || *end != '\0') {
                fprintf(stderr, "uadmin: %s: not a number\n", s);
                exit(2);
        }
        return n;
}

int
main(int argc, char **argv)
{
        if (argc != 3) {
                fprintf(stderr, "usage: uadmin cmd fcn\n");
                return 2;
        }
        if (uadmin((int)number(argv[1]), (int)number(argv[2]), 0) == -1) {
                fprintf(stderr, "uadmin: %s\n", strerror(errno));
                return 1;
        }
        return 0;
}
