/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/*
 * Keys: making a pair, and a secret key's record, which a passphrase
 * may lock (the key exclusive-ored with bcrypt_pbkdf's output).
 *
 * The record: "Ed", "BK", the rounds (big-endian; 0 for no
 * passphrase), a salt, the first bytes of the key's SHA-512 to know
 * the right passphrase by, the key's number, and the key.
 */

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "monocypher.h"
#include "pksig.h"
#include "pksig_impl.h"

int bcrypt_pbkdf(const char *, size_t, const uint8_t *, size_t, uint8_t *,
    size_t, unsigned int);

#define SALT_LEN        16
#define CHECK_LEN       8

/* The fields' places in the record. */
#define OFF_KDF         2
#define OFF_ROUNDS      4
#define OFF_SALT        8
#define OFF_CHECK       (OFF_SALT + SALT_LEN)
#define OFF_KEYNUM      (OFF_CHECK + CHECK_LEN)
#define OFF_KEY         (OFF_KEYNUM + PKSIG_KEYNUM_LEN)
#define SEC_RECLEN      (OFF_KEY + 64)

/*
 * Random bytes from the kernel. It cannot fail for a good buffer; if it
 * does, nothing made from the bytes is safe, so the program ends.
 */
void
pksig_random(void *buf, size_t len)
{
        uint8_t *p = buf;
        size_t n;

        while (len > 0) {
                n = len > 256 ? 256 : len;      /* getentropy's most */
                if (getentropy(p, n) != 0)
                        abort();
                p += n;
                len -= n;
        }
}

int
pksig_generate(struct pksig_sec *sec, struct pksig_pub *pub)
{
        uint8_t seed[32];

        pksig_random(seed, sizeof(seed));
        crypto_ed25519_key_pair(sec->key, pub->key, seed);
        pksig_random(sec->keynum, sizeof(sec->keynum));
        memcpy(pub->keynum, sec->keynum, sizeof(pub->keynum));
        return PKSIG_OK;
}

/* Lock or unlock the key in place: exclusive-or undoes itself. */
static int
mask_key(uint8_t key[64], const uint8_t *salt, uint32_t rounds,
    const char *pass)
{
        uint8_t mask[64];
        size_t i;

        if (bcrypt_pbkdf(pass, strlen(pass), salt, SALT_LEN, mask,
            sizeof(mask), rounds) != 0)
                return PKSIG_ERR_PASS;
        for (i = 0; i < sizeof(mask); i++)
                key[i] ^= mask[i];
        crypto_wipe(mask, sizeof(mask));
        return PKSIG_OK;
}

static int
sec_from_record(struct pksig_sec *sec, uint8_t *rec, const char *pass)
{
        uint8_t digest[64];
        uint32_t rounds;
        int error, differ;

        if (memcmp(rec, "Ed", 2) != 0 || memcmp(rec + OFF_KDF, "BK", 2) != 0)
                return PKSIG_ERR_FORMAT;
        rounds = (uint32_t)rec[OFF_ROUNDS] << 24 |
            (uint32_t)rec[OFF_ROUNDS + 1] << 16 |
            (uint32_t)rec[OFF_ROUNDS + 2] << 8 | rec[OFF_ROUNDS + 3];
        if (rounds > PKSIG_ROUNDS_MAX)
                return PKSIG_ERR_FORMAT;
        if (rounds != 0) {
                if (pass == NULL)
                        return PKSIG_ERR_LOCKED;
                error = mask_key(rec + OFF_KEY, rec + OFF_SALT, rounds, pass);
                if (error != PKSIG_OK)
                        return error;
        }
        crypto_sha512(digest, rec + OFF_KEY, 64);
        differ = memcmp(digest, rec + OFF_CHECK, CHECK_LEN);
        crypto_wipe(digest, sizeof(digest));
        if (differ != 0)
                return PKSIG_ERR_PASS;
        memcpy(sec->keynum, rec + OFF_KEYNUM, sizeof(sec->keynum));
        memcpy(sec->key, rec + OFF_KEY, sizeof(sec->key));
        return PKSIG_OK;
}

int
pksig_sec_parse(struct pksig_sec *sec, const char *text, size_t len,
    const char *pass)
{
        uint8_t rec[SEC_RECLEN];
        int error;

        error = pksig_text_parse(rec, sizeof(rec), text, len, NULL);
        if (error == PKSIG_OK)
                error = sec_from_record(sec, rec, pass);
        crypto_wipe(rec, sizeof(rec));
        return error;
}

int
pksig_sec_read(struct pksig_sec *sec, const char *path, const char *pass)
{
        char text[PKSIG_FILE_MAX];
        size_t len;
        int error;

        error = pksig_text_read(path, text, sizeof(text), &len);
        if (error == PKSIG_OK)
                error = pksig_sec_parse(sec, text, len, pass);
        crypto_wipe(text, sizeof(text));
        return error;
}

/* Write a secret key's file text, locked if there is a passphrase. */
int
pksig_sec_format(const struct pksig_sec *sec, const char *comment,
    const char *pass, char *buf, size_t size)
{
        uint8_t rec[SEC_RECLEN], digest[64];
        int error = PKSIG_OK;

        memset(rec, 0, OFF_SALT);
        memcpy(rec, "Ed", 2);
        memcpy(rec + OFF_KDF, "BK", 2);
        if (pass != NULL)
                rec[OFF_ROUNDS + 3] = PKSIG_ROUNDS;
        pksig_random(rec + OFF_SALT, SALT_LEN);
        crypto_sha512(digest, sec->key, sizeof(sec->key));
        memcpy(rec + OFF_CHECK, digest, CHECK_LEN);
        memcpy(rec + OFF_KEYNUM, sec->keynum, sizeof(sec->keynum));
        memcpy(rec + OFF_KEY, sec->key, sizeof(sec->key));
        if (pass != NULL)
                error = mask_key(rec + OFF_KEY, rec + OFF_SALT, PKSIG_ROUNDS,
                    pass);
        if (error == PKSIG_OK)
                error = pksig_text_format(rec, sizeof(rec), comment, buf,
                    size);
        crypto_wipe(digest, sizeof(digest));
        crypto_wipe(rec, sizeof(rec));
        return error;
}
