/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/*
 * The calls signify(1) makes that Belka's libc has not, over libsig:
 * its base64, and Ed25519 under the names of OpenBSD's crypto_api.h.
 */

#include <string.h>

#include "monocypher-ed25519.h"
#include "pksig_impl.h"
#include "crypto_api.h"

void
freezero(void *p, size_t len)
{
        if (p != NULL)
                explicit_bzero(p, len);
        free(p);
}

int
b64_ntop(const unsigned char *src, size_t len, char *dst, size_t size)
{
        if (PKSIG_BASE64_LEN(len) + 1 > size)
                return -1;
        pksig_base64_encode(dst, src, len);
        dst[PKSIG_BASE64_LEN(len)] = '\0';
        return (int)PKSIG_BASE64_LEN(len);
}

/* The number of bytes, or -1; unlike OpenBSD's, no white space. */
int
b64_pton(const char *src, unsigned char *dst, size_t size)
{
        size_t len = strlen(src), n;

        if (len % 4 != 0)
                return -1;
        n = len / 4 * 3;
        if (len > 0 && src[len - 1] == '=')
                n -= src[len - 2] == '=' ? 2 : 1;
        if (n > size || pksig_base64_decode(dst, n, src) != 0)
                return -1;
        return (int)n;
}

int
crypto_sign_ed25519_keypair(unsigned char *pk, unsigned char *sk)
{
        uint8_t seed[32];

        arc4random_buf(seed, sizeof(seed));
        crypto_ed25519_key_pair(sk, pk, seed);  /* wipes the seed */
        return 0;
}

/* The signature, then the message. */
int
crypto_sign_ed25519(unsigned char *sm, unsigned long long *smlen,
    const unsigned char *m, unsigned long long mlen, const unsigned char *sk)
{
        crypto_ed25519_sign(sm, sk, m, mlen);
        memcpy(sm + 64, m, mlen);
        *smlen = mlen + 64;
        return 0;
}

int
crypto_sign_ed25519_open(unsigned char *m, unsigned long long *mlen,
    const unsigned char *sm, unsigned long long smlen,
    const unsigned char *pk)
{
        if (smlen < 64 ||
            crypto_ed25519_check(sm, pk, sm + 64, smlen - 64) != 0)
                return -1;
        memcpy(m, sm + 64, smlen - 64);
        *mlen = smlen - 64;
        return 0;
}
