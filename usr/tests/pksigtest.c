/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/*
 * pksigtest: libsig's tests.
 *
 *   pksigtest DIR                      known answers, and files in DIR
 *   pksigtest -G PUB SEC [PASS]        make a key pair
 *   pksigtest -S SEC FILE SIG [PASS]   sign FILE
 *   pksigtest -V PUB FILE SIG          verify it
 *
 * The last three are for signify.sh, which sets them against signify.
 */

#define _DEFAULT_SOURCE         /* u_int8_t and its like, in <sha2.h> */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pksig.h"
#include "pksig_sha2.h"
#include "pksigtest.h"

int bcrypt_pbkdf(const char *, size_t, const uint8_t *, size_t, uint8_t *,
    size_t, unsigned int);

static int checks, failures;

static void
check(const char *what, int ok)
{
        checks++;
        if (!ok) {
                failures++;
                printf("pksigtest: FAIL %s\n", what);
        }
}

static size_t
unhex(uint8_t *out, const char *hex)
{
        size_t n;
        unsigned int v;

        for (n = 0; hex[2 * n] != '\0'; n++) {
                sscanf(hex + 2 * n, "%2x", &v);
                out[n] = (uint8_t)v;
        }
        return n;
}

/* A file under the test's directory, holding len bytes; open to read. */
static int
make_file(const char *path, const void *data, size_t len)
{
        int fd;

        if ((fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644)) == -1 ||
            write(fd, data, len) != (ssize_t)len ||
            lseek(fd, 0, SEEK_SET) != 0) {
                perror(path);
                exit(1);
        }
        return fd;
}

static void
test_sha2(void)
{
        static const char two[] =
            "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
        static const struct {
                const char *msg, *sha256;
        } v[] = {
                { "", "e3b0c44298fc1c149afbf4c8996fb924"
                    "27ae41e4649b934ca495991b7852b855" },
                { "abc", "ba7816bf8f01cfea414140de5dae2223"
                    "b00361a396177a9cb410ff61f20015ad" },
                { two, "248d6a61d20638b8e5c026930c3e6039"
                    "a33ce45964ff2167f6ecedd419db06c1" }
        };
        uint8_t buf[1000], digest[SHA512_DIGEST_LENGTH];
        char hex[SHA512_DIGEST_STRING_LENGTH];
        SHA2_CTX c256, c512;
        size_t i, n;

        for (i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
                SHA256Data((const uint8_t *)v[i].msg, strlen(v[i].msg), hex);
                check("SHA-256", strcmp(hex, v[i].sha256) == 0);
        }
        SHA512Data((const uint8_t *)"abc", 3, hex);
        check("SHA-512", strcmp(hex, "ddaf35a193617abacc417349ae204131"
            "12e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd"
            "454d4423643ce80e2a9ac94fa54ca49f") == 0);
        crypto_sha512(digest, (const uint8_t *)"abc", 3);
        check("Monocypher's SHA-512", unhex(buf, hex) == sizeof(digest) &&
            memcmp(digest, buf, sizeof(digest)) == 0);
        SHA512_256Data((const uint8_t *)"abc", 3, hex);
        check("SHA-512/256", strcmp(hex, "53048e2681941ef99b2e29b76b4c7dab"
            "e4c2d0c634fc6d46e0e2f13107e7af23") == 0);

        /* A million a's, in pieces of every size and alignment. */
        memset(buf, 'a', sizeof(buf));
        SHA256Init(&c256);
        SHA512Init(&c512);
        for (i = 0; i < 1000000; i += n) {
                n = i % 301 + 1;
                if (n > 1000000 - i)
                        n = 1000000 - i;
                SHA256Update(&c256, buf + i % 8, n);
                SHA512Update(&c512, buf + i % 8, n);
        }
        SHA256End(&c256, hex);
        check("SHA-256, a million", strcmp(hex,
            "cdc76e5c9914fb9281a1c7e284d73e67"
            "f1809a48a497200e046d39ccc7112cd0") == 0);
        SHA512End(&c512, hex);
        check("SHA-512, a million", strcmp(hex,
            "e718483d0ce769644e2e42c7bc15b4638e1f98b13b2044285632a803afa973eb"
            "de0ff244877ea60a4cb0432ce577c31beb009c5c2c49aa2e4eadb217ad8cc09b")
            == 0);
}

static void
test_kdf(void)
{
        /* From OpenBSD's own test of it. */
        static const char want[] = "5bbf0cc293587f1c3635555c27796598"
            "d47e579071bf427e9d8fbe842aba34d9";
        static const char want42[] = "833cf0dcf56db65608e8f0dc0ce882bd";
        uint8_t key[32], w[32];

        unhex(w, want);
        check("bcrypt_pbkdf", bcrypt_pbkdf("password", 8,
            (const uint8_t *)"salt", 4, key, 32, 4) == 0 &&
            memcmp(key, w, 32) == 0);
        unhex(w, want42);
        check("bcrypt_pbkdf, 42 rounds", bcrypt_pbkdf("password", 8,
            (const uint8_t *)"salt", 4, key, 16, 42) == 0 &&
            memcmp(key, w, 16) == 0);
}

static void
test_ed25519(const char *path)
{
        struct pksig_sec sec;
        struct pksig_pub pub;
        struct pksig_sig sig;
        struct pksig_verify v;
        uint8_t seed[32], want_pub[32], want_sig[64], msg[1024];
        size_t i, j, len;
        int fd;

        memset(sec.keynum, 7, sizeof(sec.keynum));
        memset(pub.keynum, 7, sizeof(pub.keynum));
        for (i = 0; i < sizeof(ed25519_vectors) / sizeof(ed25519_vectors[0]);
            i++) {
                unhex(seed, ed25519_vectors[i].seed);
                unhex(want_pub, ed25519_vectors[i].pub);
                unhex(want_sig, ed25519_vectors[i].sig);
                len = unhex(msg, ed25519_vectors[i].msg);
                crypto_ed25519_key_pair(sec.key, pub.key, seed);
                check("Ed25519 public key",
                    memcmp(pub.key, want_pub, 32) == 0);

                pksig_sign(&sig, &sec, msg, len);
                check("Ed25519 signature",
                    memcmp(sig.sig, want_sig, 64) == 0);
                fd = make_file(path, msg, len);
                memset(&sig, 0, sizeof(sig));
                check("a file signed", pksig_sign_fd(&sig, &sec, fd) ==
                    PKSIG_OK && memcmp(sig.sig, want_sig, 64) == 0);
                check("a file verified", pksig_verify_fd(&pub, &sig, fd) ==
                    PKSIG_OK);
                close(fd);

                check("verified a byte at a time",
                    pksig_verify_init(&v, &pub, &sig) == PKSIG_OK);
                for (j = 0; j < len; j++)
                        pksig_verify_update(&v, msg + j, 1);
                check("verified a byte at a time",
                    pksig_verify_final(&v) == PKSIG_OK);

                /* One bit wrong: in the message, in R, in S, in the key. */
                if (len > 0) {
                        msg[len / 2] ^= 1;
                        check("a changed message refused", pksig_verify(&pub,
                            &sig, msg, len) == PKSIG_ERR_BAD);
                        msg[len / 2] ^= 1;
                        check("a cut message refused", pksig_verify(&pub,
                            &sig, msg, len - 1) == PKSIG_ERR_BAD);
                }
                for (j = 0; j < 64; j += 9) {
                        sig.sig[j] ^= 0x10;
                        check("a changed signature refused", pksig_verify(
                            &pub, &sig, msg, len) == PKSIG_ERR_BAD);
                        sig.sig[j] ^= 0x10;
                }
                pub.key[3] ^= 1;
                check("a changed key refused", pksig_verify(&pub, &sig, msg,
                    len) == PKSIG_ERR_BAD);
                pub.key[3] ^= 1;
                sig.keynum[0] ^= 1;
                check("another key's number refused", pksig_verify(&pub,
                    &sig, msg, len) == PKSIG_ERR_KEYNUM);
        }

        /* S and S + L are the same scalar; only the smaller is good. */
        {
                static const uint8_t l[32] = {
                        0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
                        0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
                        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10
                };
                unsigned int carry = 0;

                pksig_sign(&sig, &sec, msg, len);
                check("the signature again", pksig_verify(&pub, &sig, msg,
                    len) == PKSIG_OK);
                for (j = 0; j < 32; j++) {
                        carry += (unsigned int)sig.sig[32 + j] + l[j];
                        sig.sig[32 + j] = (uint8_t)carry;
                        carry >>= 8;
                }
                check("a second spelling of S refused", pksig_verify(&pub,
                    &sig, msg, len) == PKSIG_ERR_BAD);
        }
}

/* A message of more than one read, signed from a file and in memory. */
static void
test_large(const char *path)
{
        struct pksig_sec sec;
        struct pksig_pub pub;
        struct pksig_sig one, two;
        size_t len = 300001, i;
        uint8_t *msg;
        int fd, p[2];

        if ((msg = malloc(len)) == NULL) {
                perror("malloc");
                exit(1);
        }
        for (i = 0; i < len; i++)
                msg[i] = (uint8_t)(i * 7 + i / 251);
        pksig_generate(&sec, &pub);
        fd = make_file(path, msg, len);
        lseek(fd, 1000, SEEK_SET);      /* signing starts at 0 all the same */
        pksig_sign(&one, &sec, msg, len);
        check("a large file signed", pksig_sign_fd(&two, &sec, fd) ==
            PKSIG_OK && memcmp(&one, &two, sizeof(one)) == 0);
        lseek(fd, 0, SEEK_SET);
        check("a large file verified", pksig_verify_fd(&pub, &two, fd) ==
            PKSIG_OK);
        check("nothing left of it refused", pksig_verify_fd(&pub, &two, fd) ==
            PKSIG_ERR_BAD);
        close(fd);
        free(msg);

        if (pipe(p) == 0) {
                check("a pipe not signed", pksig_sign_fd(&two, &sec, p[0]) ==
                    PKSIG_ERR_SYS);
                close(p[0]);
                close(p[1]);
        }
}

static void
test_formats(const char *path)
{
        struct pksig_sec sec, sec2;
        struct pksig_pub pub, pub2;
        struct pksig_sig sig, sig2;
        char text[PKSIG_FILE_MAX], bad[PKSIG_FILE_MAX + 100];
        char comment[PKSIG_COMMENT_MAX], hex[PKSIG_KEYNUM_HEX];
        size_t len, i;
        char *line;

        pksig_generate(&sec, &pub);
        pksig_generate(&sec2, &pub2);
        check("two keys differ", memcmp(&pub, &pub2, sizeof(pub)) != 0 &&
            memcmp(pub.keynum, pub2.keynum, sizeof(pub.keynum)) != 0);

        check("public key written", pksig_pub_format(&pub, "a comment", text,
            sizeof(text)) == PKSIG_OK);
        len = strlen(text);
        check("public key read", pksig_pub_parse(&pub2, text, len, comment) ==
            PKSIG_OK && memcmp(&pub, &pub2, sizeof(pub)) == 0 &&
            strcmp(comment, "a comment") == 0);
        check("a key is no signature", pksig_sig_parse(&sig, text, len,
            NULL) == PKSIG_ERR_FORMAT);
        check("a public key is no secret one", pksig_sec_parse(&sec2, text,
            len, NULL) == PKSIG_ERR_FORMAT);
        check("too small a buffer", pksig_pub_format(&pub, "a comment", text,
            len) == PKSIG_ERR_SPACE);
        check("a comment of two lines", pksig_pub_format(&pub, "a\nb", text,
            sizeof(text)) == PKSIG_ERR_FORMAT);

        /* Text cut anywhere, added to, or spelt another way. */
        pksig_pub_format(&pub, "a comment", text, sizeof(text));
        for (i = 0; i < len; i++)
                if (pksig_pub_parse(&pub2, text, i, NULL) != PKSIG_ERR_FORMAT)
                        break;
        check("a cut key refused", i == len);
        snprintf(bad, sizeof(bad), "%sx", text);
        check("text after a key refused", pksig_pub_parse(&pub2, bad, len + 1,
            NULL) == PKSIG_ERR_FORMAT);
        memcpy(bad, text, len + 1);
        bad[0] = 'U';
        check("another first line refused", pksig_pub_parse(&pub2, bad, len,
            NULL) == PKSIG_ERR_FORMAT);
        memcpy(bad, text, len + 1);
        line = strchr(bad, '\n') + 1;
        line[1] ^= 1;                   /* the algorithm's letters */
        check("another algorithm refused", pksig_pub_parse(&pub2, bad, len,
            NULL) == PKSIG_ERR_FORMAT);
        line[1] ^= 1;
        line[9] = '*';
        check("a stray character refused", pksig_pub_parse(&pub2, bad, len,
            NULL) == PKSIG_ERR_FORMAT);

        /* A signature ends in one '=' with two bits to spare. */
        pksig_sign(&sig, &sec, "x", 1);
        pksig_sig_format(&sig, "s", text, sizeof(text));
        len = strlen(text);
        check("signature read", pksig_sig_parse(&sig2, text, len, NULL) ==
            PKSIG_OK && memcmp(&sig, &sig2, sizeof(sig)) == 0);
        check("signature's padding", strcmp(text + len - 2, "=\n") == 0);
        text[len - 3]++;                /* A to B, or its like */
        check("spare bits set refused", pksig_sig_parse(&sig2, text, len,
            NULL) == PKSIG_ERR_FORMAT);

        memset(bad, 'c', sizeof(bad));
        close(make_file(path, bad, sizeof(bad)));
        check("an endless file refused", pksig_pub_read(&pub2, path) ==
            PKSIG_ERR_FORMAT);

        /* Secret keys, open and behind a passphrase. */
        check("secret key written", pksig_sec_format(&sec, "s", NULL, text,
            sizeof(text)) == PKSIG_OK);
        check("secret key read", pksig_sec_parse(&sec2, text, strlen(text),
            NULL) == PKSIG_OK && memcmp(&sec, &sec2, sizeof(sec)) == 0);
        check("secret key locked", pksig_sec_format(&sec, "s", "pass", text,
            sizeof(text)) == PKSIG_OK);
        check("no passphrase", pksig_sec_parse(&sec2, text, strlen(text),
            NULL) == PKSIG_ERR_LOCKED);
        check("the wrong passphrase", pksig_sec_parse(&sec2, text,
            strlen(text), "Pass") == PKSIG_ERR_PASS);
        check("an empty passphrase", pksig_sec_parse(&sec2, text,
            strlen(text), "") == PKSIG_ERR_PASS);
        memset(&sec2, 0, sizeof(sec2));
        check("the right passphrase", pksig_sec_parse(&sec2, text,
            strlen(text), "pass") == PKSIG_OK &&
            memcmp(&sec, &sec2, sizeof(sec)) == 0);

        pksig_keynum_hex((const uint8_t *)"\0\1\x7f\x80\xab\xcd\xef\xff",
            hex);
        check("a key's number", strcmp(hex, "00017f80abcdefff") == 0);
}

static int
report(const char *what, int error)
{
        if (error == PKSIG_OK)
                return 0;
        fprintf(stderr, "pksigtest: %s: %s\n", what, pksig_strerror(error));
        return error;
}

static int
put_text(const char *path, const char *text)
{
        FILE *f;

        if ((f = fopen(path, "w")) == NULL)
                return PKSIG_ERR_SYS;
        fputs(text, f);
        return fclose(f) == 0 ? PKSIG_OK : PKSIG_ERR_SYS;
}

/* The exit status is libsig's error, so that a script can tell them. */
static int
command(int argc, char **argv)
{
        struct pksig_sec sec;
        struct pksig_pub pub;
        struct pksig_sig sig;
        char text[PKSIG_FILE_MAX];
        const char *pass;
        int error, fd;

        if (argc < 2)
                goto usage;
        if (strcmp(argv[1], "-G") == 0 && (argc == 4 || argc == 5)) {
                pass = argc == 5 ? argv[4] : NULL;
                pksig_generate(&sec, &pub);
                if ((error = pksig_pub_format(&pub, "libsig public key", text,
                    sizeof(text))) != PKSIG_OK ||
                    (error = put_text(argv[2], text)) != PKSIG_OK)
                        return report(argv[2], error);
                if ((error = pksig_sec_format(&sec, "libsig secret key", pass,
                    text, sizeof(text))) != PKSIG_OK ||
                    (error = put_text(argv[3], text)) != PKSIG_OK)
                        return report(argv[3], error);
                return 0;
        }
        if (strcmp(argv[1], "-S") == 0 && (argc == 5 || argc == 6)) {
                pass = argc == 6 ? argv[5] : NULL;
                if ((error = pksig_sec_read(&sec, argv[2], pass)) != PKSIG_OK)
                        return report(argv[2], error);
                if ((fd = open(argv[3], O_RDONLY)) == -1 ||
                    (error = pksig_sign_fd(&sig, &sec, fd)) != PKSIG_OK)
                        return report(argv[3],
                            fd == -1 ? PKSIG_ERR_SYS : error);
                if ((error = pksig_sig_format(&sig, "libsig signature", text,
                    sizeof(text))) != PKSIG_OK ||
                    (error = put_text(argv[4], text)) != PKSIG_OK)
                        return report(argv[4], error);
                return 0;
        }
        if (strcmp(argv[1], "-V") == 0 && argc == 5) {
                if ((error = pksig_pub_read(&pub, argv[2])) != PKSIG_OK)
                        return report(argv[2], error);
                if ((error = pksig_sig_read(&sig, argv[4])) != PKSIG_OK)
                        return report(argv[4], error);
                if ((fd = open(argv[3], O_RDONLY)) == -1)
                        return report(argv[3], PKSIG_ERR_SYS);
                return report(argv[3], pksig_verify_fd(&pub, &sig, fd));
        }
usage:
        fprintf(stderr, "usage: pksigtest DIR | -G PUB SEC [PASS] | "
            "-S SEC FILE SIG [PASS] | -V PUB FILE SIG\n");
        return 100;
}

int
main(int argc, char **argv)
{
        char path[1024];

        if (argc != 2 || argv[1][0] == '-')
                return command(argc, argv);
        snprintf(path, sizeof(path), "%s/pksigtest.data", argv[1]);
        test_sha2();
        test_kdf();
        test_ed25519(path);
        test_large(path);
        test_formats(path);
        printf("pksigtest: %d failures\n", failures);
        return failures != 0;
}
