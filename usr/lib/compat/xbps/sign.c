/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/*
 * xbps-rindex --sign and --sign-pkg, with a secret key of signify's
 * (signify -G) through libsig. In place of upstream's RSA
 * (bin/xbps-rindex/sign.c). See sig.c for the files.
 *
 * Upstream's --sign only puts a public key in the index. Here it signs
 * the index, and is done again after each change to it.
 */

#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <xbps.h>
#include "defs.h"
#include "pksig.h"
#include "sig.h"

/*
 * Read the secret key, with XBPS_PASSPHRASE or by asking if it has a
 * passphrase.
 */
static int
key_read(struct pksig_sec *sec, struct pksig_pub *pub, const char *path)
{
        const char *pass;
        char *typed;
        int error;

        if (path == NULL) {
                xbps_error_printf("--privkey unset: a secret key, made by "
                    "signify -G, is needed\n");
                return EXIT_FAILURE;
        }
        error = pksig_sec_read(sec, path, NULL);
        if (error == PKSIG_ERR_LOCKED) {
                if ((pass = getenv("XBPS_PASSPHRASE")) != NULL) {
                        error = pksig_sec_read(sec, path, pass);
                } else if ((typed = getpass("passphrase: ")) != NULL) {
                        error = pksig_sec_read(sec, path, typed);
                        crypto_wipe(typed, strlen(typed));
                }
        }
        if (error != PKSIG_OK) {
                xbps_error_printf("%s: %s\n", path, pksig_strerror(error));
                crypto_wipe(sec, sizeof(*sec));
                return EXIT_FAILURE;
        }
        /* The secret key's second half is the public key. */
        memcpy(pub->keynum, sec->keynum, sizeof(pub->keynum));
        memcpy(pub->key, sec->key + 32, sizeof(pub->key));
        return 0;
}

/* Write PATH.SUFFIX, whole or not at all. */
static int
write_text(const char *path, const char *suffix, const char *text)
{
        char name[PATH_MAX], tmp[PATH_MAX];
        size_t len = strlen(text);
        int fd, r;

        r = snprintf(name, sizeof(name), "%s.%s", path, suffix);
        if (r > 0 && (size_t)r < sizeof(name))
                r = snprintf(tmp, sizeof(tmp), "%s.XXXXXX", name);
        if (r < 0 || (size_t)r >= sizeof(tmp)) {
                xbps_error_printf("%s: %s\n", path, strerror(ENAMETOOLONG));
                return EXIT_FAILURE;
        }
        if ((fd = mkstemp(tmp)) == -1) {
                xbps_error_printf("%s: %s\n", tmp, strerror(errno));
                return EXIT_FAILURE;
        }
        if (write(fd, text, len) != (ssize_t)len || fchmod(fd, 0644) == -1 ||
            fsync(fd) == -1 || rename(tmp, name) == -1) {
                xbps_error_printf("%s: %s\n", name, strerror(errno));
                close(fd);
                unlink(tmp);
                return EXIT_FAILURE;
        }
        close(fd);
        return 0;
}

/* Write PATH.sig. */
static int
sign_file(const struct pksig_sec *sec, const char *path)
{
        struct pksig_sig sig;
        char text[PKSIG_FILE_MAX];
        int fd, error;

        if ((fd = open(path, O_RDONLY | O_CLOEXEC)) == -1) {
                xbps_error_printf("%s: %s\n", path, strerror(errno));
                return EXIT_FAILURE;
        }
        error = pksig_sign_fd(&sig, sec, fd);
        close(fd);
        if (error == PKSIG_OK)
                error = pksig_sig_format(&sig, "xbps signature", text,
                    sizeof(text));
        if (error != PKSIG_OK) {
                xbps_error_printf("failed to sign %s: %s\n", path,
                    pksig_strerror(error));
                return EXIT_FAILURE;
        }
        return write_text(path, "sig", text);
}

/* Has the file a good signature by this key already? */
static bool
is_signed(const struct pksig_pub *pub, const char *path)
{
        struct pksig_sig sig;
        char name[PATH_MAX];
        int fd, r, error;

        r = snprintf(name, sizeof(name), "%s.sig", path);
        if (r < 0 || (size_t)r >= sizeof(name) ||
            pksig_sig_read(&sig, name) != PKSIG_OK ||
            (fd = open(path, O_RDONLY | O_CLOEXEC)) == -1)
                return false;
        error = pksig_verify_fd(pub, &sig, fd);
        close(fd);
        return error == PKSIG_OK;
}

/* Sign repodir's index, with the lock on it held. */
static int
sign_index(struct xbps_handle *xhp, const char *repodir, const char *arch,
    const struct pksig_sec *sec, const struct pksig_pub *pub,
    const char *signedby, const char *compression)
{
        struct xbps_repo *repo;
        xbps_dictionary_t meta;
        char path[PATH_MAX], text[PKSIG_FILE_MAX];
        uint64_t last = 0, now;
        unsigned int count;
        int r;

        r = snprintf(path, sizeof(path), "%s/%s-repodata", repodir, arch);
        if (r < 0 || (size_t)r >= sizeof(path)) {
                xbps_error_printf("%s: %s\n", repodir, strerror(ENAMETOOLONG));
                return EXIT_FAILURE;
        }
        if ((repo = xbps_repo_open(xhp, repodir)) == NULL) {
                xbps_error_printf("%s: cannot read repository data: %s\n",
                    _XBPS_RINDEX, strerror(errno));
                return EXIT_FAILURE;
        }
        count = xbps_dictionary_count(repo->idx);

        /*
         * Each signing's time is later than the last's, whatever the
         * clock says, or clients would refuse the new index as old.
         */
        now = (uint64_t)time(NULL);
        if (repo->idxmeta != NULL) {
                xbps_dictionary_get_uint64(repo->idxmeta, SIG_META_TIME, &last);
                if (signedby == NULL)
                        xbps_dictionary_get_cstring_nocopy(repo->idxmeta,
                            "signature-by", &signedby);
        }
        if (now <= last)
                now = last + 1;

        if ((meta = xbps_dictionary_create()) == NULL ||
            !xbps_dictionary_set_cstring(meta, "signature-type", "ed25519") ||
            !xbps_dictionary_set_cstring(meta, SIG_META_ARCH, arch) ||
            !xbps_dictionary_set_uint64(meta, SIG_META_TIME, now) ||
            (signedby != NULL && !xbps_dictionary_set_cstring(meta,
            "signature-by", signedby))) {
                xbps_error_printf("%s\n", strerror(ENOMEM));
                r = -ENOMEM;
        } else {
                r = repodata_flush(repodir, arch, repo->index, repo->stage,
                    meta, compression);
        }
        if (meta != NULL)
                xbps_object_release(meta);
        xbps_repo_release(repo);
        if (r < 0)
                return EXIT_FAILURE;

        if (pksig_pub_format(pub, "xbps repository key", text,
            sizeof(text)) != PKSIG_OK || write_text(path, "pub", text) != 0 ||
            sign_file(sec, path) != 0)
                return EXIT_FAILURE;
        printf("Signed the index (%u package%s)\n", count,
            count == 1 ? "" : "s");
        return 0;
}

int
sign_repo(struct xbps_handle *xhp, const char *repodir, const char *privkey,
    const char *signedby, const char *compression)
{
        const char *arch = xhp->target_arch ? xhp->target_arch :
            xhp->native_arch;
        struct pksig_sec sec;
        struct pksig_pub pub;
        int lockfd, rv;

        if (key_read(&sec, &pub, privkey) != 0)
                return EXIT_FAILURE;
        lockfd = xbps_repo_lock(repodir, arch);
        if (lockfd < 0) {
                xbps_error_printf("cannot lock repository %s: %s\n", repodir,
                    strerror(-lockfd));
                rv = EXIT_FAILURE;
        } else {
                rv = sign_index(xhp, repodir, arch, &sec, &pub, signedby,
                    compression);
                xbps_repo_unlock(repodir, arch, lockfd);
        }
        crypto_wipe(&sec, sizeof(sec));
        return rv;
}

/* After a change to the index: sign it again, or say that it needs it. */
int
sign_again(struct xbps_handle *xhp, const char *repodir, const char *privkey,
    const char *signedby, const char *compression)
{
        const char *arch = xhp->target_arch ? xhp->target_arch :
            xhp->native_arch;
        struct pksig_sig sig;
        char path[PATH_MAX];
        int r;

        if (privkey != NULL)
                return sign_repo(xhp, repodir, privkey, signedby, compression);
        r = snprintf(path, sizeof(path), "%s/%s-repodata.sig", repodir, arch);
        if (r > 0 && (size_t)r < sizeof(path) &&
            pksig_sig_read(&sig, path) == PKSIG_OK)
                xbps_warn_printf("%s: the index is signed; if it changed, "
                    "sign it again with --sign\n", repodir);
        return 0;
}

int
sign_pkgs(struct xbps_handle *xhp, int args, int argmax, char **argv,
    const char *privkey, bool force)
{
        struct pksig_sec sec;
        struct pksig_pub pub;
        int i, rv = 0;

        (void)xhp;
        if (key_read(&sec, &pub, privkey) != 0)
                return EXIT_FAILURE;
        for (i = args; i < argmax && rv == 0; i++) {
                if (!force && is_signed(&pub, argv[i])) {
                        xbps_verbose_printf("skipping %s, signed already.\n",
                            argv[i]);
                        continue;
                }
                if ((rv = sign_file(&sec, argv[i])) == 0)
                        printf("signed successfully %s\n", argv[i]);
        }
        crypto_wipe(&sec, sizeof(sec));
        return rv;
}
