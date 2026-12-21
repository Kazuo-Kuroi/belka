/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-21
 * SPDX-License-Identifier: MIT
 */

/*
 * What libcurses.so.1 takes from the compat library in programs, for
 * itself alone (it is compiled with hidden visibility).
 */

#include <stdio.h>
#include <stdio_ext.h>

int fpurge(FILE *);

int
fpurge(FILE *fp)
{
        __fpurge(fp);
        return 0;
}
