/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-21
 * SPDX-License-Identifier: MIT
 */

/*
 * Releases: a directory, here or served by HTTP or FTP, of
 *
 *   release             what is in it (below)
 *   release.sig         its signature, signify's
 *   NAME.manifest       each fileset's manifest (manifest.c)
 *   NAME.tar.zst        and its files, a tar archive
 *
 * "release" is text:
 *
 *   belka-release 1
 *   release 0.3
 *   build 20261221183000
 *   fileset NAME MANIFEST-SHA256 ARCHIVE-SIZE ARCHIVE-SHA256
 *
 * Only its signature is trusted, by a key in /usr/share/sysinstall/keys;
 * everything else is checked against a hash that hangs from it, before
 * it is used, so it does not matter how a release was carried.
 */

#define _DEFAULT_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <fetch.h>

#include "pksig.h"
#include "pksig_sha2.h"
#include "sysinstall.h"

struct item {
        char            name[NAME_LEN];
        uint8_t         mhash[HASH_LEN];
        uint64_t        asize;
        uint8_t         ahash[HASH_LEN];
        struct manifest *manifest;
};

struct release {
        char            *src;
        int             url;
        char            label[NAME_LEN];
        uint64_t        build;
        struct item     item[MAX_SETS];
        int             nitems;
};

const char *
arch_name(void)
{
        static struct utsname u;

        if (u.machine[0] == '\0' && uname(&u) == -1)
                die("uname: %s", strerror(errno));
        return u.machine;
}

static fetchIO *
get(const struct release *r, const char *name)
{
        char *url = path_of(r->src, name);
        fetchIO *f;

        if ((f = fetchGetURL(url, "")) == NULL)
                die("%s: %s", url, fetchLastErrString);
        free(url);
        return f;
}

/* A small file of the release. */
static char *
get_text(const struct release *r, const char *name, size_t max, size_t *lenp)
{
        char *path, *buf;
        size_t len = 0, room = 65536;
        fetchIO *f;
        ssize_t n;

        if (!r->url) {
                path = path_of(r->src, name);
                if ((buf = read_file(path, max, lenp)) == NULL)
                        die("%s: %s", path, strerror(errno));
                free(path);
                return buf;
        }
        f = get(r, name);
        buf = xmalloc(room);
        for (;;) {
                if (room - len < 2)
                        buf = xrealloc(buf, room *= 2);
                if ((n = fetchIO_read(f, buf + len, room - len - 1)) <= 0)
                        break;
                if ((len += (size_t)n) > max)
                        die("%s/%s: too large", r->src, name);
        }
        fetchIO_close(f);
        if (n < 0)
                die("%s/%s: cut short", r->src, name);
        buf[len] = '\0';
        *lenp = len;
        return buf;
}

static void
check_signature(const struct release *r, const char *text, size_t len)
{
        struct pksig_sig sig;
        struct pksig_pub pub;
        struct dirent *de;
        char *stext, *path;
        size_t slen, n;
        int error, nkeys = 0;
        DIR *d;

        stext = get_text(r, "release.sig", PKSIG_FILE_MAX, &slen);
        if ((error = pksig_sig_parse(&sig, stext, slen, NULL)) != PKSIG_OK)
                die("%s/release.sig: %s", r->src, pksig_strerror(error));
        free(stext);
        if ((d = opendir(KEY_DIR)) != NULL) {
                while ((de = readdir(d)) != NULL) {
                        n = strlen(de->d_name);
                        if (n < 5 || strcmp(de->d_name + n - 4, ".pub") != 0)
                                continue;
                        path = path_of(KEY_DIR, de->d_name);
                        if ((error = pksig_pub_read(&pub, path)) != PKSIG_OK)
                                warn_("%s: %s", path, pksig_strerror(error));
                        else {
                                nkeys++;
                                if (memcmp(pub.keynum, sig.keynum,
                                    sizeof(sig.keynum)) == 0 &&
                                    pksig_verify(&pub, &sig, text, len) ==
                                    PKSIG_OK) {
                                        free(path);
                                        closedir(d);
                                        return;
                                }
                        }
                        free(path);
                }
                closedir(d);
        }
        if (nkeys == 0)
                die("there is no key to check a release with in %s", KEY_DIR);
        die("%s: not signed by a key in %s", r->src, KEY_DIR);
}

/* The release CONF names, if none was given. */
static char *
default_source(void)
{
        char *text = read_file(CONF, 65536, NULL), *line, *end;

        for (line = text; line != NULL; line = end) {
                if ((end = strchr(line, '\n')) != NULL)
                        *end++ = '\0';
                if (strncmp(line, "release ", 8) == 0 && line[8] != '\0')
                        return xstrdup(line + 8);
        }
        die("no release: give one with -r, or name one in %s", CONF);
}

struct release *
release_open(const char *src)
{
        struct release *r = xmalloc(sizeof(*r));
        char *text, *line, *next, *word;
        struct item *it;
        size_t len;
        int lineno = 0;

        memset(r, 0, sizeof(*r));
        r->src = src != NULL ? xstrdup(src) : default_source();
        r->url = strncmp(r->src, "http://", 7) == 0 ||
            strncmp(r->src, "ftp://", 6) == 0;
        if (!r->url && strstr(r->src, "://") != NULL)
                die("%s: a release is a directory, or http:// or ftp:// (it "
                    "is signed, so it needs no https)", r->src);
        fetchTimeout = 60;
        text = get_text(r, "release", 65536, &len);
        check_signature(r, text, len);
        for (line = text; line < text + len; line = next) {
                if ((next = strchr(line, '\n')) == NULL)
                        goto bad;
                *next++ = '\0';
                if (++lineno == 1) {
                        if (strcmp(line, "belka-release 1") != 0)
                                goto bad;
                        continue;
                }
                if ((word = next_word(&line)) == NULL || line == NULL)
                        goto bad;
                if (strcmp(word, "release") == 0) {
                        if (strlen(line) >= sizeof(r->label))
                                goto bad;
                        strcpy(r->label, line);
                } else if (strcmp(word, "build") == 0) {
                        if (parse_num(line, 10, INT64_MAX, &r->build) != 0)
                                goto bad;
                } else if (strcmp(word, "fileset") == 0) {
                        if (r->nitems == MAX_SETS)
                                goto bad;
                        it = &r->item[r->nitems++];
                        word = next_word(&line);
                        if (word == NULL || strlen(word) >= NAME_LEN ||
                            !path_ok(word) || strchr(word, '/') != NULL)
                                goto bad;
                        strcpy(it->name, word);
                        if ((word = next_word(&line)) == NULL ||
                            hash_parse(word, it->mhash) != 0 ||
                            parse_num(next_word(&line), 10, INT64_MAX,
                            &it->asize) != 0 ||
                            (word = next_word(&line)) == NULL ||
                            hash_parse(word, it->ahash) != 0 || line != NULL)
                                goto bad;
                } else
                        goto bad;
        }
        if (r->build == 0 || r->label[0] == '\0' || r->nitems == 0)
                goto bad;
        free(text);
        return r;
bad:
        die("%s/release: not understood", r->src);
}

const char *
release_label(const struct release *r)
{
        return r->label;
}

/* The i'th fileset's name; 0 past the last. */
int
release_name(const struct release *r, int i, const char **namep)
{
        if (i >= r->nitems)
                return 0;
        *namep = r->item[i].name;
        return 1;
}

static struct item *
find(struct release *r, const char *name)
{
        int i;

        for (i = 0; i < r->nitems; i++)
                if (strcmp(r->item[i].name, name) == 0)
                        return &r->item[i];
        die("%s: no fileset %s in release %s", r->src, name, r->label);
}

struct manifest *
release_manifest(struct release *r, const char *name)
{
        struct item *it = find(r, name);
        uint8_t hash[HASH_LEN];
        char file[NAME_LEN + 16];
        const char *why;
        char *text;
        size_t len;

        if (it->manifest != NULL)
                return it->manifest;
        snprintf(file, sizeof(file), "%s.manifest", name);
        text = get_text(r, file, MANIFEST_MAX, &len);
        hash_mem(text, len, hash);
        if (memcmp(hash, it->mhash, HASH_LEN) != 0)
                die("%s/%s: not the release's (its hash is wrong)", r->src,
                    file);
        if ((it->manifest = manifest_parse(text, len, name, &why)) == NULL)
                die("%s/%s: %s", r->src, file, why);
        if (it->manifest->build != r->build)
                die("%s/%s: of another build", r->src, file);
        return it->manifest;
}

/*
 * The fileset's archive, checked, open at its start. A fetched one is
 * kept in the staging directory, without a name.
 */
int
release_archive(struct release *r, const char *name)
{
        static uint8_t buf[65536];
        struct item *it = find(r, name);
        uint8_t hash[HASH_LEN];
        char file[NAME_LEN + 16], *path;
        uint64_t total = 0;
        fetchIO *f = NULL;
        SHA2_CTX ctx;
        ssize_t n, w, off;
        int fd;

        snprintf(file, sizeof(file), "%s.tar.zst", name);
        path = path_of(r->url ? STAGING : r->src, file);
        if (r->url) {
                f = get(r, file);
                fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        } else
                fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd == -1 || (r->url && unlink(path) == -1))
                die("%s: %s", path, strerror(errno));
        SHA256Init(&ctx);
        for (;;) {
                n = r->url ? fetchIO_read(f, buf, sizeof(buf)) :
                    read(fd, buf, sizeof(buf));
                if (n == 0)
                        break;
                if (n < 0) {
                        if (!r->url && errno == EINTR)
                                continue;
                        die("%s/%s: %s", r->src, file,
                            r->url ? "cut short" : strerror(errno));
                }
                if ((total += (uint64_t)n) > it->asize)
                        break;
                SHA256Update(&ctx, buf, (size_t)n);
                for (off = 0; r->url && off < n; off += w)
                        if ((w = write(fd, buf + off,
                            (size_t)(n - off))) == -1)
                                die("%s: %s", path, strerror(errno));
        }
        if (f != NULL)
                fetchIO_close(f);
        SHA256Final(hash, &ctx);
        if (total != it->asize || memcmp(hash, it->ahash, HASH_LEN) != 0)
                die("%s/%s: not the release's (its hash is wrong)", r->src,
                    file);
        if (lseek(fd, 0, SEEK_SET) == -1)
                die("%s: %s", path, strerror(errno));
        free(path);
        return fd;
}
