/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/*
 * xbps's signatures: ed25519, in signify's files, through libsig. In
 * place of upstream's RSA (lib/verifysig.c, lib/pubkey2fp.c), and of
 * its fetching of a repository's index (doc/design/decisions.md,
 * "xbps signed with ed25519").
 *
 * A repository served to others holds, beside its packages,
 *
 *      ARCH-repodata           the index
 *      ARCH-repodata.sig       its signature
 *      ARCH-repodata.pub       the public key, for whoever lacks it
 *      PACKAGE.xbps.sig        a package's signature
 *
 * and nothing of a remote repository is parsed before its signature is
 * found good: the signature and the key are two lines of text each,
 * read by libsig, and the index is bytes until then.
 *
 * Keys are trusted from two places. Those in xbps.d/keys, the base's
 * and the administrator's, are good for any repository. The one in a
 * repository's own directory of the metadata, trusted.pub, was accepted
 * for that repository when it was first used, and is good for no other.
 * A repository once known is not asked about again: another key for it
 * is refused.
 */

#include <sys/stat.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <archive.h>
#include <archive_entry.h>

#include "xbps_api_impl.h"
#include "fetch.h"
#include "pksig.h"
#include "sig.h"

#define INDEX_MAX       (512 * 1024 * 1024)     /* bytes, as it is served */
#define TRUSTED         "trusted.pub"

struct buf {
        char    *data;
        size_t  len;
};

/* What a signature is over: a buffer, or an open file. */
struct message {
        const struct buf *buf;
        int             fd;
};

/*
 * What an index being checked is: one just fetched; that, where a new
 * repository's key may be asked about; or the one kept.
 */
enum check {
        CHECK_NEW,
        CHECK_FIRST,
        CHECK_KEPT
};

/* Why something was refused, for the caller to report. */
struct why {
        char    text[PATH_MAX + 256];
};

static int
refuse(struct why *why, int error, const char *fmt, ...)
{
        va_list ap;

        va_start(ap, fmt);
        vsnprintf(why->text, sizeof(why->text), fmt, ap);
        va_end(ap);
        return -error;
}

static int
read_file(const char *path, struct buf *b, size_t max)
{
        struct stat st;
        size_t off = 0;
        ssize_t n;
        int fd, error;

        b->data = NULL;
        b->len = 0;
        if ((fd = open(path, O_RDONLY | O_CLOEXEC)) == -1)
                return -errno;
        if (fstat(fd, &st) == -1)
                goto err;
        if (!S_ISREG(st.st_mode) || (uint64_t)st.st_size > max) {
                errno = EFBIG;
                goto err;
        }
        if ((b->data = malloc((size_t)st.st_size + 1)) == NULL)
                goto err;
        while (off < (size_t)st.st_size) {
                n = read(fd, b->data + off, (size_t)st.st_size - off);
                if (n == -1 && errno == EINTR)
                        continue;
                if (n == -1)
                        goto err;
                if (n == 0)
                        break;
                off += (size_t)n;
        }
        b->len = off;
        close(fd);
        return 0;
err:
        error = errno;
        free(b->data);
        b->data = NULL;
        close(fd);
        return -error;
}

/* Write a file whole or not at all: under another name, then renamed. */
static int
write_file(const char *path, const void *data, size_t len)
{
        char *tmp;
        size_t off = 0;
        ssize_t n;
        int fd, error;

        tmp = xbps_xasprintf("%s.XXXXXX", path);
        if ((fd = mkstemp(tmp)) == -1) {
                error = errno;
                free(tmp);
                return -error;
        }
        while (off < len) {
                n = write(fd, (const char *)data + off, len - off);
                if (n == -1 && errno == EINTR)
                        continue;
                if (n == -1)
                        goto err;
                off += (size_t)n;
        }
        if (fchmod(fd, 0644) == -1 || fsync(fd) == -1 ||
            rename(tmp, path) == -1)
                goto err;
        close(fd);
        free(tmp);
        return 0;
err:
        error = errno;
        close(fd);
        unlink(tmp);
        free(tmp);
        return -error;
}

/* Fetch a URL into memory, refusing one longer than max. */
static int
fetch_buf(const char *url, struct buf *b, size_t max, struct why *why)
{
        struct url *u;
        fetchIO *f = NULL;
        char chunk[16384], *grown;
        const char *msg;
        size_t size = 0;
        ssize_t n;
        int error = EIO;

        b->data = NULL;
        b->len = 0;
        fetchLastErrCode = 0;
        if ((u = fetchParseURL(url)) == NULL)
                return refuse(why, EINVAL, "`%s': not a URL", url);
        if ((f = fetchGet(u, NULL)) == NULL) {
                if (fetchLastErrCode == FETCH_UNAVAIL)
                        error = ENOENT;
                goto err;
        }
        while ((n = fetchIO_read(f, chunk, sizeof(chunk))) > 0) {
                if ((size_t)n > max - b->len) {
                        fetchIO_close(f);
                        fetchFreeURL(u);
                        free(b->data);
                        b->data = NULL;
                        return refuse(why, EFBIG, "`%s' is too long", url);
                }
                if (b->len + (size_t)n > size) {
                        size = 2 * size + sizeof(chunk);
                        if ((grown = realloc(b->data, size)) == NULL) {
                                error = ENOMEM;
                                goto err;
                        }
                        b->data = grown;
                }
                memcpy(b->data + b->len, chunk, (size_t)n);
                b->len += (size_t)n;
        }
        if (n < 0)
                goto err;
        fetchIO_close(f);
        fetchFreeURL(u);
        return 0;
err:
        msg = xbps_fetch_error_string();
        (void)refuse(why, error, "failed to fetch `%s': %s", url,
            msg != NULL ? msg : strerror(error));
        if (f != NULL)
                fetchIO_close(f);
        fetchFreeURL(u);
        free(b->data);
        b->data = NULL;
        return -error;
}

/* A repository's directory under the metadata's; the caller frees it. */
static char *
repo_dir(struct xbps_handle *xhp, const char *uri)
{
        char *name, *dir;

        if ((name = xbps_get_remote_repo_string(uri)) == NULL)
                return NULL;
        dir = xbps_xasprintf("%s/%s", xhp->metadir, name);
        free(name);
        return dir;
}

/* Is msg signed by this key? A key of another number is not tried. */
static int
key_verify(const struct pksig_pub *pub, const struct pksig_sig *sig,
    const struct message *msg)
{
        if (memcmp(pub->keynum, sig->keynum, sizeof(pub->keynum)) != 0)
                return PKSIG_ERR_KEYNUM;
        if (msg->buf != NULL)
                return pksig_verify(pub, sig, msg->buf->data, msg->buf->len);
        if (lseek(msg->fd, 0, SEEK_SET) == -1)
                return PKSIG_ERR_SYS;
        return pksig_verify_fd(pub, sig, msg->fd);
}

/*
 * Is msg signed by a key trusted for this repository? PKSIG_OK;
 * PKSIG_ERR_KEYNUM if no trusted key has the signature's number; or
 * what was wrong with the signature by the one that does. Two keys may
 * have one number, so each is tried.
 */
static int
trusted_verify(struct xbps_handle *xhp, const char *uri,
    const struct pksig_sig *sig, const struct message *msg)
{
        const char *dirs[] = { xhp->sysconfdir, xhp->confdir };
        struct pksig_pub pub;
        char *path, *dir;
        glob_t g;
        size_t i, j;
        int error, result = PKSIG_ERR_KEYNUM;

        if ((dir = repo_dir(xhp, uri)) != NULL) {
                path = xbps_xasprintf("%s/" TRUSTED, dir);
                if (pksig_pub_read(&pub, path) == PKSIG_OK)
                        result = key_verify(&pub, sig, msg);
                free(path);
                free(dir);
        }
        for (i = 0; i < 2 && result != PKSIG_OK; i++) {
                path = xbps_xasprintf("%s/keys/*.pub", dirs[i]);
                if (glob(path, 0, NULL, &g) == 0) {
                        for (j = 0; j < g.gl_pathc && result != PKSIG_OK; j++) {
                                if (pksig_pub_read(&pub, g.gl_pathv[j]) !=
                                    PKSIG_OK) {
                                        xbps_warn_printf("%s: not a public "
                                            "key, ignored\n", g.gl_pathv[j]);
                                        continue;
                                }
                                error = key_verify(&pub, sig, msg);
                                if (error != PKSIG_ERR_KEYNUM)
                                        result = error;
                        }
                        globfree(&g);
                }
                free(path);
        }
        return result;
}

/*
 * Has this repository been used before, and so its key settled? If the
 * directory can't be read, say that it has: that refuses.
 */
static bool
repo_known(const char *dir)
{
        static const char suffix[] = "-repodata";
        struct dirent *d;
        size_t len;
        bool known = false;
        DIR *dp;

        if ((dp = opendir(dir)) == NULL)
                return errno != ENOENT;
        while (!known && (d = readdir(dp)) != NULL) {
                len = strlen(d->d_name);
                known = strcmp(d->d_name, TRUSTED) == 0 ||
                    (len >= sizeof(suffix) - 1 &&
                    strcmp(d->d_name + len - (sizeof(suffix) - 1),
                    suffix) == 0);
        }
        closedir(dp);
        return known;
}

/*
 * An index signed by a key we don't have. If the repository is a new
 * one, fetch the key it offers, see that the index is signed by it, and
 * ask, showing the key itself: its number proves nothing.
 */
static int
trust_first(struct xbps_handle *xhp, const char *uri, const char *arch,
    const struct pksig_sig *sig, const struct message *msg, struct why *why)
{
        struct pksig_pub pub;
        struct buf b;
        char text[PKSIG_FILE_MAX], *url, *path, *line, *dir;
        int error;

        if ((dir = repo_dir(xhp, uri)) == NULL)
                return refuse(why, EINVAL, "`%s': not a URL", uri);
        if (repo_known(dir)) {
                error = refuse(why, EPERM, "`%s' is signed by another key "
                    "than before: refused. If its owner did change keys, "
                    "remove %s to be asked again", uri, dir);
                free(dir);
                return error;
        }
        url = xbps_xasprintf("%s/%s-repodata.pub", uri, arch);
        error = fetch_buf(url, &b, PKSIG_FILE_MAX, why);
        free(url);
        if (error != 0) {
                free(dir);
                return error;
        }
        error = pksig_pub_parse(&pub, b.data, b.len, NULL);
        free(b.data);
        if (error == PKSIG_OK)
                error = key_verify(&pub, sig, msg);
        if (error != PKSIG_OK) {
                free(dir);
                return refuse(why, EPERM, "`%s': the index is not signed by "
                    "the key offered with it: %s", uri, pksig_strerror(error));
        }

        error = pksig_pub_format(&pub, "xbps repository key", text,
            sizeof(text));
        if (error != PKSIG_OK || (line = strchr(text, '\n')) == NULL) {
                free(dir);
                return refuse(why, EINVAL, "%s", pksig_strerror(error));
        }
        line = strdup(line + 1);
        if (line == NULL) {
                free(dir);
                return refuse(why, ENOMEM, "%s", strerror(ENOMEM));
        }
        line[strcspn(line, "\n")] = '\0';
        if (xbps_set_cb_state(xhp, XBPS_STATE_REPO_KEY_IMPORT, 0, line,
            "`%s' is signed by a key that is not trusted yet.", uri) <= 0) {
                error = refuse(why, EPERM, "`%s': its key is not trusted",
                    uri);
        } else {
                path = xbps_xasprintf("%s/" TRUSTED, dir);
                error = write_file(path, text, strlen(text));
                if (error != 0)
                        (void)refuse(why, -error, "failed to write %s: %s",
                            path, strerror(-error));
                free(path);
        }
        free(line);
        free(dir);
        return error;
}

/* An index's metadata; NULL if it is not an index or has none. */
static xbps_dictionary_t
index_meta(const struct buf *b)
{
        xbps_dictionary_t meta = NULL;
        struct archive_entry *entry;
        struct archive *ar;
        const char *name;

        if ((ar = xbps_archive_read_new()) == NULL)
                return NULL;
        if (archive_read_open_memory(ar, b->data, b->len) == ARCHIVE_OK) {
                while (archive_read_next_header(ar, &entry) == ARCHIVE_OK) {
                        name = archive_entry_pathname(entry);
                        if (name == NULL || strcmp(name, XBPS_REPODATA_META))
                                continue;
                        if (archive_entry_size(entry) > 0)
                                meta = xbps_archive_get_dictionary(ar, entry);
                        break;
                }
        }
        archive_read_free(ar);
        return meta;
}

/* When an index was signed; 0 if it does not say. */
static uint64_t
index_time(const struct buf *b)
{
        xbps_dictionary_t meta;
        uint64_t t = 0;

        if ((meta = index_meta(b)) != NULL) {
                xbps_dictionary_get_uint64(meta, SIG_META_TIME, &t);
                xbps_object_release(meta);
        }
        return t;
}

/*
 * Check a remote repository's index: signed by a trusted key, for this
 * architecture, and not older than the one kept. The one kept was
 * checked before it was written, and is in a directory only the
 * administrator writes to, so its time is taken as it is.
 */
static int
index_check(struct xbps_handle *xhp, const char *uri, const char *arch,
    const struct buf *index, const struct buf *sigtext, enum check check,
    struct why *why)
{
        struct message msg = { index, -1 };
        struct pksig_sig sig;
        struct buf kept;
        xbps_dictionary_t meta;
        const char *for_arch = NULL;
        char *dir, *path;
        uint64_t new_time = 0, kept_time = 0;
        int error;

        error = pksig_sig_parse(&sig, sigtext->data, sigtext->len, NULL);
        if (error == PKSIG_OK)
                error = trusted_verify(xhp, uri, &sig, &msg);
        if (error == PKSIG_ERR_KEYNUM) {
                if (check != CHECK_FIRST)
                        return refuse(why, EPERM, "`%s' is signed by a key "
                            "that is not trusted: see xbps-install -S", uri);
                if ((error = trust_first(xhp, uri, arch, &sig, &msg, why)) != 0)
                        return error;
        } else if (error != PKSIG_OK) {
                return refuse(why, EPERM, "`%s': the index's signature is not "
                    "valid: %s", uri, pksig_strerror(error));
        }

        if ((meta = index_meta(index)) != NULL) {
                xbps_dictionary_get_uint64(meta, SIG_META_TIME, &new_time);
                xbps_dictionary_get_cstring_nocopy(meta, SIG_META_ARCH,
                    &for_arch);
        }
        error = 0;
        if (new_time == 0 || for_arch == NULL || strcmp(for_arch, arch) != 0)
                error = refuse(why, EPERM, "`%s': its index was not signed "
                    "for %s", uri, arch);
        if (meta != NULL)
                xbps_object_release(meta);
        if (error != 0 || check == CHECK_KEPT)
                return error;

        if ((dir = repo_dir(xhp, uri)) == NULL)
                return refuse(why, EINVAL, "`%s': not a URL", uri);
        path = xbps_xasprintf("%s/%s-repodata", dir, arch);
        if (read_file(path, &kept, INDEX_MAX) == 0) {
                kept_time = index_time(&kept);
                free(kept.data);
        }
        free(path);
        free(dir);
        if (new_time < kept_time)
                return refuse(why, EPERM, "`%s': its index is older than the "
                    "one already seen: refused", uri);
        return 0;
}

/*
 * Bring a remote repository's index up to date, in the working
 * directory, which is the repository's. The signature is fetched first:
 * if it is the one kept, so is the index.
 */
int HIDDEN
xbps_repo_sync_signed(struct xbps_handle *xhp, const char *uri,
    const char *arch)
{
        struct buf sig, kept = { NULL, 0 }, index = { NULL, 0 };
        struct why why = { "" };
        const char *msg;
        char *url, *name, *signame, *new, *part;
        int error;

        name = xbps_xasprintf("%s-repodata", arch);
        signame = xbps_xasprintf("%s.sig", name);
        new = xbps_xasprintf("%s.new", name);
        part = xbps_xasprintf("%s.part", new);

        url = xbps_xasprintf("%s/%s", uri, signame);
        error = fetch_buf(url, &sig, PKSIG_FILE_MAX, &why);
        free(url);
        if (error != 0) {
                sig.data = NULL;
                goto out;
        }

        if (read_file(signame, &kept, PKSIG_FILE_MAX) == 0 &&
            kept.len == sig.len && memcmp(kept.data, sig.data, sig.len) == 0 &&
            read_file(name, &index, INDEX_MAX) == 0 &&
            index_check(xhp, uri, arch, &index, &sig, CHECK_KEPT,
            &why) == 0)
                goto out;
        free(index.data);
        index.data = NULL;

        /* Never go on with what an earlier try left. */
        (void)unlink(new);
        (void)unlink(part);
        url = xbps_xasprintf("%s/%s", uri, name);
        if (xbps_fetch_file_dest(xhp, url, new, NULL) == -1) {
                error = errno != 0 ? errno : EIO;
                msg = xbps_fetch_error_string();
                error = refuse(&why, error, "failed to fetch `%s': %s", url,
                    msg != NULL ? msg : strerror(error));
                free(url);
                goto out;
        }
        free(url);
        if ((error = read_file(new, &index, INDEX_MAX)) != 0) {
                (void)refuse(&why, -error, "failed to read %s: %s", new,
                    strerror(-error));
                goto out;
        }
        error = index_check(xhp, uri, arch, &index, &sig, CHECK_FIRST, &why);
        if (error != 0)
                goto out;
        if (rename(new, name) == -1) {
                error = -errno;
                (void)refuse(&why, -error, "failed to write %s: %s", name,
                    strerror(-error));
        } else if ((error = write_file(signame, sig.data, sig.len)) != 0) {
                (void)refuse(&why, -error, "failed to write %s: %s", signame,
                    strerror(-error));
        }
out:
        if (error != 0) {
                (void)unlink(new);
                (void)unlink(part);
                xbps_set_cb_state(xhp, XBPS_STATE_REPOSYNC_FAIL, -error, NULL,
                    "[reposync] %s", why.text);
                errno = -error;
        }
        free(sig.data);
        free(kept.data);
        free(index.data);
        free(name);
        free(signame);
        free(new);
        free(part);
        return error != 0 ? -1 : 0;
}

/*
 * A remote repository's index, checked, for xbps_repo_open to read from
 * memory, so that what is read is what was checked: the one kept, or
 * with -M one just fetched.
 */
int HIDDEN
xbps_repo_read_signed(struct xbps_repo *repo, char **data, size_t *len)
{
        struct xbps_handle *xhp = repo->xhp;
        struct buf index = { NULL, 0 }, sig = { NULL, 0 };
        struct why why = { "" };
        char *dir, *path;
        int error;

        if (xhp->flags & XBPS_FLAG_REPOS_MEMSYNC) {
                path = xbps_xasprintf("%s/%s-repodata.sig", repo->uri,
                    repo->arch);
                error = fetch_buf(path, &sig, PKSIG_FILE_MAX, &why);
                free(path);
                if (error == 0) {
                        path = xbps_xasprintf("%s/%s-repodata", repo->uri,
                            repo->arch);
                        error = fetch_buf(path, &index, INDEX_MAX, &why);
                        free(path);
                }
        } else {
                if ((dir = repo_dir(xhp, repo->uri)) == NULL)
                        return -EINVAL;
                path = xbps_xasprintf("%s/%s-repodata", dir, repo->arch);
                error = read_file(path, &index, INDEX_MAX);
                if (error == -ENOENT) { /* not fetched yet: said by callers */
                        free(path);
                        free(dir);
                        return error;
                }
                if (error == 0) {
                        free(path);
                        path = xbps_xasprintf("%s/%s-repodata.sig", dir,
                            repo->arch);
                        error = read_file(path, &sig, PKSIG_FILE_MAX);
                }
                if (error != 0)
                        (void)refuse(&why, -error, "%s: %s", path,
                            strerror(-error));
                free(path);
                free(dir);
        }
        if (error == 0)
                error = index_check(xhp, repo->uri, repo->arch, &index, &sig,
                    (xhp->flags & XBPS_FLAG_REPOS_MEMSYNC) ? CHECK_NEW :
                    CHECK_KEPT, &why);
        free(sig.data);
        if (error != 0) {
                xbps_error_printf("failed to open repository: %s\n", why.text);
                free(index.data);
                return error;
        }
        *data = index.data;
        *len = index.len;
        return 0;
}

/*
 * A package from a remote repository, with its signature beside it.
 * This is not enough to install it: any package the key ever signed
 * passes, so the caller also holds it to the hash in the signed index.
 */
bool
xbps_verify_file_signature(struct xbps_repo *repo, const char *fname)
{
        struct message msg = { NULL, -1 };
        struct pksig_sig sig;
        char *path;
        int error;

        path = xbps_xasprintf("%s.sig", fname);
        error = pksig_sig_read(&sig, path);
        if (error == PKSIG_OK) {
                if ((msg.fd = open(fname, O_RDONLY | O_CLOEXEC)) == -1) {
                        error = PKSIG_ERR_SYS;
                } else {
                        error = trusted_verify(repo->xhp, repo->uri, &sig,
                            &msg);
                        close(msg.fd);
                }
        }
        if (error != PKSIG_OK)
                xbps_dbg_printf("%s: %s\n", path, pksig_strerror(error));
        free(path);
        return error == PKSIG_OK;
}
