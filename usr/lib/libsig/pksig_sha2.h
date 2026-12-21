/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/*
 * The hashes in libsig, OpenBSD's <sha2.h>: SHA256Init, SHA256Update,
 * SHA256Final and SHA256File, and SHA-512's. Its header expects macros
 * that OpenBSD's own headers define, and u_int8_t and its like: a
 * strict C99 program defines _DEFAULT_SOURCE to have them.
 */

#ifndef _PKSIG_SHA2_H_
#define _PKSIG_SHA2_H_

#include <sys/types.h>
#include <stddef.h>
#include <stdint.h>

#ifndef __BEGIN_DECLS
#define __BEGIN_DECLS
#define __END_DECLS
#endif
#ifndef __bounded__
#define __bounded__(...)        __unused__
#endif

#include <sha2.h>

#endif /* _PKSIG_SHA2_H_ */
