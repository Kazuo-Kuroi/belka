/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-31
 * SPDX-License-Identifier: MIT
 */

/*
 * Belka: what libsndio's files take from sndio's bsd-compat.h. libc has
 * clock_gettime; issetugid is the compat library's, which libsndio does
 * not link, so it is asked here.
 */

#ifndef BSD_COMPAT_H
#define BSD_COMPAT_H

#include <sys/types.h>
#include <unistd.h>

#define issetugid()     (getuid() != geteuid() || getgid() != getegid())

#endif /* BSD_COMPAT_H */
