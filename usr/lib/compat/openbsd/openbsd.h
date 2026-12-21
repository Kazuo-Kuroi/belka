/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/*
 * What OpenBSD's sources (contrib/openbsd) expect of their system,
 * included ahead of every one of them (mk/libsig.mk). arc4random_buf
 * makes keys here, so it is libsig's, straight from the kernel, and
 * not the compat library's small generator.
 */

#ifndef _COMPAT_OPENBSD_H_
#define _COMPAT_OPENBSD_H_

#include <sys/types.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef __BEGIN_DECLS
#define __BEGIN_DECLS
#define __END_DECLS
#endif

/* GCC and Clang have not OpenBSD's bounds attribute. */
#define __bounded__(...)        __unused__

/* libc's aliases for its own calls: none. A clone is a real alias. */
#define DEF_WEAK(sym)           struct __openbsd_unused
#define MAKE_CLONE(dst, src) \
        extern __typeof(src) dst __attribute__((__alias__(#src)))

void pksig_random(void *, size_t);
#define arc4random_buf(p, n)    pksig_random((p), (n))

/* <util.h> */
int bcrypt_pbkdf(const char *, size_t, const uint8_t *, size_t, uint8_t *,
    size_t, unsigned int);

/* pledge(2): Belka has none. */
#define pledge(promises, execpromises)  0

/* <stdlib.h>, <resolv.h> (openbsd.c) */
void freezero(void *, size_t);
int b64_ntop(const unsigned char *, size_t, char *, size_t);
int b64_pton(const char *, unsigned char *, size_t);

/*
 * readpassphrase(3): its open of the terminal is a plain one here, and
 * Belka's terminals have no status character and no TCSASOFT. The
 * getpass beside it gives way to libc's.
 */
#define __pledge_open           open
#define TCSASOFT                0
#define VSTATUS                 (NCCS - 1)
#define _PASSWORD_LEN           128
#define getpass                 openbsd_getpass

#endif /* _COMPAT_OPENBSD_H_ */
