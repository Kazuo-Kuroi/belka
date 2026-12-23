/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * Memory mapping: protections and flags for mmap(), mprotect(), and the
 * segment drivers, with the System V values. MAP_ANON is not in
 * UnixWare 2, which mapped /dev/zero instead; it takes the value later
 * System V releases gave it.
 */

#ifndef _SYS_MMAN_H_
#define _SYS_MMAN_H_

#define PROT_NONE       0x0
#define PROT_READ       0x1
#define PROT_WRITE      0x2
#define PROT_EXEC       0x4
#define PROT_ALL        (PROT_READ | PROT_WRITE | PROT_EXEC)

#define MAP_SHARED      0x001
#define MAP_PRIVATE     0x002
#define MAP_TYPE        0x00f
#define MAP_FIXED       0x010
#define MAP_ANON        0x100

#define MS_ASYNC        0x1             /* msync() */
#define MS_INVALIDATE   0x2
#define MS_SYNC         0x4

/* memcntl() commands, System V's; MC_LOCKAS takes mlockall's flags. */
#define MC_SYNC         1               /* not done: msync */
#define MC_LOCK         2               /* lock a range (mlock) */
#define MC_UNLOCK       3               /* unlock it (munlock) */
#define MC_ADVISE       4               /* not done: madvise */
#define MC_LOCKAS       5               /* lock the address space */
#define MC_UNLOCKAS     6               /* unlock it */

#define MCL_CURRENT     0x1             /* what is mapped now */
#define MCL_FUTURE      0x2             /* and what is mapped later */

#define MAP_FAILED      ((void *)-1)

#endif /* _SYS_MMAN_H_ */
