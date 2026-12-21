/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/*
 * signify's files: their two lines of text, and the records of public
 * keys and signatures. The text is read strictly, since it comes from
 * outside: one spelling of the base64, and nothing after its line.
 */

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "pksig.h"
#include "pksig_impl.h"

#define COMMENT_HEAD    "untrusted comment: "
#define COMMENT_HEADLEN (sizeof(COMMENT_HEAD) - 1)

static const char base64_digits[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

void
pksig_base64_encode(char *out, const uint8_t *in, size_t len)
{
        uint32_t v;

        while (len > 0) {
                v = (uint32_t)in[0] << 16;
                if (len > 1)
                        v |= (uint32_t)in[1] << 8;
                if (len > 2)
                        v |= in[2];
                out[0] = base64_digits[v >> 18];
                out[1] = base64_digits[v >> 12 & 63];
                out[2] = len > 1 ? base64_digits[v >> 6 & 63] : '=';
                out[3] = len > 2 ? base64_digits[v & 63] : '=';
                out += 4;
                in += len > 3 ? 3 : len;
                len -= len > 3 ? 3 : len;
        }
}

static int
base64_value(char c)
{
        const char *p;

        if (c == '\0' || (p = strchr(base64_digits, c)) == NULL)
                return -1;
        return (int)(p - base64_digits);
}

/* Exactly len bytes from PKSIG_BASE64_LEN(len) characters: 0, or -1. */
int
pksig_base64_decode(uint8_t *out, size_t len, const char *in)
{
        uint32_t v;
        size_t n, i;
        int d;

        while (len > 0) {
                n = len > 3 ? 3 : len;
                v = 0;
                for (i = 0; i < 4; i++) {
                        if (i <= n)
                                d = base64_value(in[i]);
                        else
                                d = in[i] == '=' ? 0 : -1;
                        if (d < 0)
                                return -1;
                        v = v << 6 | (uint32_t)d;
                }
                /* The bits past the last byte must be clear. */
                if ((v & (0xffffffU >> (8 * n))) != 0)
                        return -1;
                for (i = 0; i < n; i++)
                        out[i] = (uint8_t)(v >> (16 - 8 * i));
                out += n;
                in += 4;
                len -= n;
        }
        return 0;
}

/* Take a record of reclen bytes, and its comment, from a file's text. */
int
pksig_text_parse(void *rec, size_t reclen, const char *text, size_t len,
    char *comment)
{
        const char *nl, *line;
        size_t n;

        if (len <= COMMENT_HEADLEN ||
            memcmp(text, COMMENT_HEAD, COMMENT_HEADLEN) != 0)
                return PKSIG_ERR_FORMAT;
        if ((nl = memchr(text, '\n', len)) == NULL)
                return PKSIG_ERR_FORMAT;
        n = (size_t)(nl - text) - COMMENT_HEADLEN;
        if (n == 0 || n >= PKSIG_COMMENT_MAX ||
            memchr(text, '\0', (size_t)(nl - text)) != NULL)
                return PKSIG_ERR_FORMAT;

        line = nl + 1;
        if (len - (size_t)(line - text) != PKSIG_BASE64_LEN(reclen) + 1 ||
            line[PKSIG_BASE64_LEN(reclen)] != '\n' ||
            pksig_base64_decode(rec, reclen, line) != 0)
                return PKSIG_ERR_FORMAT;

        if (comment != NULL) {
                memcpy(comment, text + COMMENT_HEADLEN, n);
                comment[n] = '\0';
        }
        return PKSIG_OK;
}

/* Write a record as a file's text, a string in buf. */
int
pksig_text_format(const void *rec, size_t reclen, const char *comment,
    char *buf, size_t size)
{
        size_t n = strlen(comment);

        if (n == 0 || n >= PKSIG_COMMENT_MAX || strchr(comment, '\n') != NULL)
                return PKSIG_ERR_FORMAT;
        if (size < COMMENT_HEADLEN + n + 1 + PKSIG_BASE64_LEN(reclen) + 2)
                return PKSIG_ERR_SPACE;
        memcpy(buf, COMMENT_HEAD, COMMENT_HEADLEN);
        buf += COMMENT_HEADLEN;
        memcpy(buf, comment, n);
        buf += n;
        *buf++ = '\n';
        pksig_base64_encode(buf, rec, reclen);
        buf += PKSIG_BASE64_LEN(reclen);
        *buf++ = '\n';
        *buf = '\0';
        return PKSIG_OK;
}

/* Read a small file whole; one that fills the buffer is too long. */
int
pksig_text_read(const char *path, char *buf, size_t size, size_t *lenp)
{
        size_t len = 0;
        ssize_t n;
        int fd, error;

        if ((fd = open(path, O_RDONLY | O_CLOEXEC)) == -1)
                return PKSIG_ERR_SYS;
        while (len < size) {
                if ((n = read(fd, buf + len, size - len)) == -1) {
                        if (errno == EINTR)
                                continue;
                        error = errno;
                        close(fd);
                        errno = error;
                        return PKSIG_ERR_SYS;
                }
                if (n == 0)
                        break;
                len += (size_t)n;
        }
        close(fd);
        if (len == size)
                return PKSIG_ERR_FORMAT;
        *lenp = len;
        return PKSIG_OK;
}

/*
 * A public key's and a signature's record: "Ed", the key's number, and
 * the key or the signature.
 */
static int
record_parse(uint8_t *keynum, uint8_t *body, size_t bodylen,
    const char *text, size_t len, char *comment)
{
        uint8_t rec[PKSIG_RECORD_MAX];
        int error;

        error = pksig_text_parse(rec, 2 + PKSIG_KEYNUM_LEN + bodylen, text,
            len, comment);
        if (error != PKSIG_OK)
                return error;
        if (memcmp(rec, "Ed", 2) != 0)
                return PKSIG_ERR_FORMAT;
        memcpy(keynum, rec + 2, PKSIG_KEYNUM_LEN);
        memcpy(body, rec + 2 + PKSIG_KEYNUM_LEN, bodylen);
        return PKSIG_OK;
}

static int
record_read(uint8_t *keynum, uint8_t *body, size_t bodylen, const char *path)
{
        char text[PKSIG_FILE_MAX];
        size_t len;
        int error;

        if ((error = pksig_text_read(path, text, sizeof(text), &len)) !=
            PKSIG_OK)
                return error;
        return record_parse(keynum, body, bodylen, text, len, NULL);
}

static int
record_format(const uint8_t *keynum, const uint8_t *body, size_t bodylen,
    const char *comment, char *buf, size_t size)
{
        uint8_t rec[PKSIG_RECORD_MAX];

        memcpy(rec, "Ed", 2);
        memcpy(rec + 2, keynum, PKSIG_KEYNUM_LEN);
        memcpy(rec + 2 + PKSIG_KEYNUM_LEN, body, bodylen);
        return pksig_text_format(rec, 2 + PKSIG_KEYNUM_LEN + bodylen,
            comment, buf, size);
}

int
pksig_pub_parse(struct pksig_pub *pub, const char *text, size_t len,
    char comment[PKSIG_COMMENT_MAX])
{
        return record_parse(pub->keynum, pub->key, sizeof(pub->key), text,
            len, comment);
}

int
pksig_sig_parse(struct pksig_sig *sig, const char *text, size_t len,
    char comment[PKSIG_COMMENT_MAX])
{
        return record_parse(sig->keynum, sig->sig, sizeof(sig->sig), text,
            len, comment);
}

int
pksig_pub_read(struct pksig_pub *pub, const char *path)
{
        return record_read(pub->keynum, pub->key, sizeof(pub->key), path);
}

int
pksig_sig_read(struct pksig_sig *sig, const char *path)
{
        return record_read(sig->keynum, sig->sig, sizeof(sig->sig), path);
}

int
pksig_pub_format(const struct pksig_pub *pub, const char *comment, char *buf,
    size_t size)
{
        return record_format(pub->keynum, pub->key, sizeof(pub->key),
            comment, buf, size);
}

int
pksig_sig_format(const struct pksig_sig *sig, const char *comment, char *buf,
    size_t size)
{
        return record_format(sig->keynum, sig->sig, sizeof(sig->sig),
            comment, buf, size);
}

/* A key's number in hexadecimal, to name its file by. */
void
pksig_keynum_hex(const uint8_t keynum[PKSIG_KEYNUM_LEN],
    char hex[PKSIG_KEYNUM_HEX])
{
        static const char digits[] = "0123456789abcdef";
        size_t i;

        for (i = 0; i < PKSIG_KEYNUM_LEN; i++) {
                hex[2 * i] = digits[keynum[i] >> 4];
                hex[2 * i + 1] = digits[keynum[i] & 15];
        }
        hex[2 * i] = '\0';
}

const char *
pksig_strerror(int error)
{
        switch (error) {
        case PKSIG_OK:
                return "no error";
        case PKSIG_ERR_SYS:
                return strerror(errno);
        case PKSIG_ERR_FORMAT:
                return "not a signify file of the kind expected";
        case PKSIG_ERR_KEYNUM:
                return "signed by another key";
        case PKSIG_ERR_BAD:
                return "signature does not match";
        case PKSIG_ERR_LOCKED:
                return "the secret key needs its passphrase";
        case PKSIG_ERR_PASS:
                return "wrong passphrase, or a damaged secret key";
        case PKSIG_ERR_CHANGED:
                return "the file changed while it was signed";
        case PKSIG_ERR_SPACE:
                return "buffer too small";
        }
        return "unknown error";
}
