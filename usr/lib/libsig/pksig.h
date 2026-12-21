/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/*
 * libsig: ed25519 signatures of files, in signify's formats, for
 * whatever installs software: sysinstall and xbps.
 *
 * A key or signature file is two lines: "untrusted comment: " and a
 * comment, which nothing vouches for, then base64 of the algorithm
 * ("Ed"), the key's number and the key or signature. The number says
 * which key made a signature, to find it by; it is random, chosen by
 * the key's maker, and proves nothing. Trust is in the key itself.
 *
 * The signature is plain Ed25519 (RFC 8032) over the whole message, so
 * signify verifies what this signs and the reverse. Messages are read
 * in pieces, whatever their size.
 *
 * Every function that can fail gives PKSIG_OK, 0, or one of the
 * errors below.
 */

#ifndef _PKSIG_H_
#define _PKSIG_H_

#include <stddef.h>
#include <stdint.h>

#include "monocypher-ed25519.h"

#define PKSIG_KEYNUM_LEN        8
#define PKSIG_COMMENT_MAX       1024    /* with its NUL */
#define PKSIG_FILE_MAX          2048    /* more than any file's text */
#define PKSIG_KEYNUM_HEX        (2 * PKSIG_KEYNUM_LEN + 1)
#define PKSIG_ROUNDS            42      /* signify's, behind a passphrase */
#define PKSIG_ROUNDS_MAX        65536   /* refused above: minutes of work */

enum {
        PKSIG_OK,
        PKSIG_ERR_SYS,          /* a system call: see errno */
        PKSIG_ERR_FORMAT,       /* not a file of the kind asked for */
        PKSIG_ERR_KEYNUM,       /* signed by a key of another number */
        PKSIG_ERR_BAD,          /* the signature is not the message's */
        PKSIG_ERR_LOCKED,       /* the secret key needs its passphrase */
        PKSIG_ERR_PASS,         /* the wrong passphrase, or a damaged key */
        PKSIG_ERR_CHANGED,      /* the file changed as it was signed */
        PKSIG_ERR_SPACE         /* the caller's buffer is too small */
};

struct pksig_pub {
        uint8_t keynum[PKSIG_KEYNUM_LEN];
        uint8_t key[32];
};

struct pksig_sec {
        uint8_t keynum[PKSIG_KEYNUM_LEN];
        uint8_t key[64];        /* the seed, then the public key */
};

struct pksig_sig {
        uint8_t keynum[PKSIG_KEYNUM_LEN];
        uint8_t sig[64];
};

/* A verification under way; its fields are pksig_verify_*'s. */
struct pksig_verify {
        crypto_sha512_ctx hash;
        struct pksig_pub  pub;
        struct pksig_sig  sig;
};

const char *pksig_strerror(int);

/* The files' text (pksig_fmt.c). A comment buffer may be NULL. */
int pksig_pub_parse(struct pksig_pub *, const char *, size_t,
    char [PKSIG_COMMENT_MAX]);
int pksig_sig_parse(struct pksig_sig *, const char *, size_t,
    char [PKSIG_COMMENT_MAX]);
int pksig_pub_read(struct pksig_pub *, const char *);
int pksig_sig_read(struct pksig_sig *, const char *);
int pksig_pub_format(const struct pksig_pub *, const char *, char *, size_t);
int pksig_sig_format(const struct pksig_sig *, const char *, char *, size_t);
void pksig_keynum_hex(const uint8_t [PKSIG_KEYNUM_LEN],
    char [PKSIG_KEYNUM_HEX]);

/* Keys (pksig_key.c). A NULL passphrase is none. */
int pksig_generate(struct pksig_sec *, struct pksig_pub *);
int pksig_sec_parse(struct pksig_sec *, const char *, size_t, const char *);
int pksig_sec_read(struct pksig_sec *, const char *, const char *);
int pksig_sec_format(const struct pksig_sec *, const char *, const char *,
    char *, size_t);
void pksig_random(void *, size_t);

/* Signing and verifying (pksig_sign.c). */
int pksig_sign_fd(struct pksig_sig *, const struct pksig_sec *, int);
void pksig_sign(struct pksig_sig *, const struct pksig_sec *, const void *,
    size_t);
int pksig_verify_init(struct pksig_verify *, const struct pksig_pub *,
    const struct pksig_sig *);
void pksig_verify_update(struct pksig_verify *, const void *, size_t);
int pksig_verify_final(struct pksig_verify *);
int pksig_verify_fd(const struct pksig_pub *, const struct pksig_sig *, int);
int pksig_verify(const struct pksig_pub *, const struct pksig_sig *,
    const void *, size_t);

#endif /* _PKSIG_H_ */
