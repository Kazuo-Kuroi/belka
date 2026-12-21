/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/*
 * What xbps uses of OpenSSL's <openssl/sha.h>, on libsig's SHA-256.
 * Belka has no OpenSSL; under this name xbps's sources stay as they
 * came.
 */

#ifndef _COMPAT_XBPS_OPENSSL_SHA_H_
#define _COMPAT_XBPS_OPENSSL_SHA_H_

#include "pksig_sha2.h"

typedef SHA2_CTX SHA256_CTX;

#define SHA256_Init(ctx)                SHA256Init(ctx)
#define SHA256_Update(ctx, data, len) \
        SHA256Update((ctx), (const uint8_t *)(data), (len))
#define SHA256_Final(digest, ctx)       SHA256Final((digest), (ctx))

#endif /* _COMPAT_XBPS_OPENSSL_SHA_H_ */
