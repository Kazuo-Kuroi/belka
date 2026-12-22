/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/*
 * sysconfig(name), System V's call 137: one number about the running
 * system, for the C library's sysconf(); it returns the value, or fails
 * with EINVAL for a name it does not know. The names and their numbers
 * are Belka's own.
 *
 * This header is shared with user programs and uses no kernel types.
 */

#ifndef _SYS_SYSCONFIG_H_
#define _SYS_SYSCONFIG_H_

#define _CONFIG_NPROC_CONF      1       /* processors the kernel found */
#define _CONFIG_NPROC_ONLN      2       /* processors running */
#define _CONFIG_PHYS_PAGES      3       /* pages under the page allocator */
#define _CONFIG_AVPHYS_PAGES    4       /* of those, free or cached */
#define _CONFIG_ARG_MAX         5       /* bytes of exec arguments and environment */

#endif /* !_SYS_SYSCONFIG_H_ */
