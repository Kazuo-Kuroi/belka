/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * The host compiler defines __linux__, and imported code that takes it
 * for Linux asks for this header (cron's closeall.c): the limits are
 * the C library's, and NR_OPEN none above them.
 */

#include <limits.h>

/* Linux's ceiling on descriptors; sysconf(_SC_OPEN_MAX) is Belka's. */
#ifndef NR_OPEN
#define NR_OPEN         0
#endif
