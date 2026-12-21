/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/*
 * Signing and verifying, Ed25519 as RFC 8032 has it, over a message in
 * pieces. A signature is R and S; with h the SHA-512 of R, the public
 * key and the message, it is good if S times the base point is R plus h
 * times the key. Verifying reads the message once. Signing needs it
 * twice, since R itself comes from a hash of the message.
 */

#include <sys/types.h>
#include <sys/stat.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>

#include "monocypher.h"
#include "pksig.h"

#define IO_SIZE         32768

/* The parts of a signature being made; secret but for bigr. */
struct signing {
        uint8_t scalar[32];     /* the secret scalar */
        uint8_t prefix[32];     /* what R's hash starts with */
        uint8_t r[32];          /* R's scalar */
        uint8_t bigr[32];       /* R */
};

static void
signing_begin(struct signing *s, const struct pksig_sec *sec)
{
        uint8_t a[64];

        crypto_sha512(a, sec->key, 32);
        crypto_eddsa_trim_scalar(s->scalar, a);
        memcpy(s->prefix, a + 32, 32);
        crypto_wipe(a, sizeof(a));
}

/* R, from the hash of the prefix and the message. */
static void
signing_r(struct signing *s, const uint8_t hash[64])
{
        crypto_eddsa_reduce(s->r, hash);
        crypto_eddsa_scalarbase(s->bigr, s->r);
}

/* S, from the hash of R, the public key and the message. */
static void
signing_end(struct signing *s, const struct pksig_sec *sec,
    const uint8_t hash[64], struct pksig_sig *sig)
{
        uint8_t h[32];

        crypto_eddsa_reduce(h, hash);
        memcpy(sig->keynum, sec->keynum, sizeof(sig->keynum));
        memcpy(sig->sig, s->bigr, 32);
        crypto_eddsa_mul_add(sig->sig + 32, h, s->scalar, s->r);
}

void
pksig_sign(struct pksig_sig *sig, const struct pksig_sec *sec,
    const void *msg, size_t len)
{
        memcpy(sig->keynum, sec->keynum, sizeof(sig->keynum));
        crypto_ed25519_sign(sig->sig, sec->key, msg, len);
}

/* Add a file's first len bytes to one hash, or two. */
static int
hash_file(int fd, off_t len, crypto_sha512_ctx *one, crypto_sha512_ctx *two)
{
        uint8_t buf[IO_SIZE];
        off_t off = 0;
        size_t want;
        ssize_t n;

        while (off < len) {
                want = len - off < IO_SIZE ? (size_t)(len - off) : IO_SIZE;
                if ((n = pread(fd, buf, want, off)) == -1) {
                        if (errno == EINTR)
                                continue;
                        return PKSIG_ERR_SYS;
                }
                if (n == 0)
                        return PKSIG_ERR_CHANGED;       /* it shrank */
                crypto_sha512_update(one, buf, (size_t)n);
                if (two != NULL)
                        crypto_sha512_update(two, buf, (size_t)n);
                off += n;
        }
        return PKSIG_OK;
}

/*
 * Sign a regular file, from its start whatever the descriptor's offset.
 *
 * R's scalar must never serve two messages: two signatures with one R
 * and different hashes give the secret key away. It comes from the
 * first reading and h from the second, so a file changed between them
 * would make such a signature. The second reading therefore hashes for
 * R again, and nothing is given out unless both agree.
 */
int
pksig_sign_fd(struct pksig_sig *sig, const struct pksig_sec *sec, int fd)
{
        crypto_sha512_ctx rhash, hhash;
        struct signing s;
        struct stat st;
        uint8_t first[64], again[64], h[64];
        int error;

        if (fstat(fd, &st) == -1)
                return PKSIG_ERR_SYS;
        if (!S_ISREG(st.st_mode)) {
                errno = EINVAL;
                return PKSIG_ERR_SYS;
        }
        signing_begin(&s, sec);

        crypto_sha512_init(&rhash);
        crypto_sha512_update(&rhash, s.prefix, sizeof(s.prefix));
        error = hash_file(fd, st.st_size, &rhash, NULL);
        crypto_sha512_final(&rhash, first);
        if (error != PKSIG_OK)
                goto out;
        signing_r(&s, first);

        crypto_sha512_init(&rhash);
        crypto_sha512_update(&rhash, s.prefix, sizeof(s.prefix));
        crypto_sha512_init(&hhash);
        crypto_sha512_update(&hhash, s.bigr, sizeof(s.bigr));
        crypto_sha512_update(&hhash, sec->key + 32, 32);
        error = hash_file(fd, st.st_size, &hhash, &rhash);
        crypto_sha512_final(&rhash, again);
        crypto_sha512_final(&hhash, h);
        if (error == PKSIG_OK && crypto_verify64(first, again) != 0)
                error = PKSIG_ERR_CHANGED;
        if (error == PKSIG_OK)
                signing_end(&s, sec, h, sig);
        crypto_wipe(again, sizeof(again));
out:
        crypto_wipe(first, sizeof(first));
        crypto_wipe(&s, sizeof(s));
        return error;
}

/* Begin to verify a message; refused if another key made the signature. */
int
pksig_verify_init(struct pksig_verify *v, const struct pksig_pub *pub,
    const struct pksig_sig *sig)
{
        if (memcmp(pub->keynum, sig->keynum, sizeof(pub->keynum)) != 0)
                return PKSIG_ERR_KEYNUM;
        v->pub = *pub;
        v->sig = *sig;
        crypto_sha512_init(&v->hash);
        crypto_sha512_update(&v->hash, sig->sig, 32);
        crypto_sha512_update(&v->hash, pub->key, sizeof(pub->key));
        return PKSIG_OK;
}

void
pksig_verify_update(struct pksig_verify *v, const void *data, size_t len)
{
        crypto_sha512_update(&v->hash, data, len);
}

/* The verdict: until this gives PKSIG_OK, the message is not to be used. */
int
pksig_verify_final(struct pksig_verify *v)
{
        uint8_t hash[64], h[32];

        crypto_sha512_final(&v->hash, hash);
        crypto_eddsa_reduce(h, hash);
        if (crypto_eddsa_check_equation(v->sig.sig, v->pub.key, h) != 0)
                return PKSIG_ERR_BAD;
        return PKSIG_OK;
}

/*
 * Verify what is left to read of a descriptor. A caller that then uses
 * the file must use this descriptor, not its name, and must be the only
 * one able to write it: what was verified is what was read here.
 */
int
pksig_verify_fd(const struct pksig_pub *pub, const struct pksig_sig *sig,
    int fd)
{
        struct pksig_verify v;
        uint8_t buf[IO_SIZE];
        ssize_t n;
        int error;

        if ((error = pksig_verify_init(&v, pub, sig)) != PKSIG_OK)
                return error;
        for (;;) {
                if ((n = read(fd, buf, sizeof(buf))) == -1) {
                        if (errno == EINTR)
                                continue;
                        return PKSIG_ERR_SYS;
                }
                if (n == 0)
                        break;
                pksig_verify_update(&v, buf, (size_t)n);
        }
        return pksig_verify_final(&v);
}

int
pksig_verify(const struct pksig_pub *pub, const struct pksig_sig *sig,
    const void *msg, size_t len)
{
        struct pksig_verify v;
        int error;

        if ((error = pksig_verify_init(&v, pub, sig)) != PKSIG_OK)
                return error;
        pksig_verify_update(&v, msg, len);
        return pksig_verify_final(&v);
}
