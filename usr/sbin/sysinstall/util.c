/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-21
 * SPDX-License-Identifier: MIT
 */

/* Files, hashes and text, for sysinstall. */

#define _DEFAULT_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "pksig_sha2.h"
#include "sysinstall.h"

void *
xmalloc(size_t n)
{
        void *p = malloc(n != 0 ? n : 1);

        if (p == NULL)
                die("out of memory");
        return p;
}

void *
xrealloc(void *old, size_t n)
{
        void *p = realloc(old, n != 0 ? n : 1);

        if (p == NULL)
                die("out of memory");
        return p;
}

char *
xstrdup(const char *s)
{
        size_t n = strlen(s) + 1;

        return memcpy(xmalloc(n), s, n);
}

/* dir/name, allocated. */
char *
path_of(const char *dir, const char *name)
{
        size_t n = strlen(dir) + strlen(name) + 2;
        char *p = xmalloc(n);

        snprintf(p, n, "%s/%s", dir, name);
        return p;
}

/*
 * A file's bytes, with a NUL after them; one larger than max is EFBIG.
 */
char *
read_file(const char *path, size_t max, size_t *lenp)
{
        size_t len = 0, room = 65536;
        char *buf = xmalloc(room);
        int fd, error = 0;
        ssize_t n = 0;

        if ((fd = open(path, O_RDONLY | O_CLOEXEC)) == -1) {
                error = errno;
                free(buf);
                errno = error;
                return NULL;
        }
        for (;;) {
                if (room - len < 2)
                        buf = xrealloc(buf, room *= 2);
                n = read(fd, buf + len, room - len - 1);
                if (n == -1 && errno == EINTR)
                        continue;
                if (n <= 0)
                        break;
                len += (size_t)n;
                if (len > max)
                        break;
        }
        if (n == -1)
                error = errno;
        else if (len > max)
                error = EFBIG;
        close(fd);
        if (error != 0) {
                free(buf);
                errno = error;
                return NULL;
        }
        buf[len] = '\0';
        if (lenp != NULL)
                *lenp = len;
        return buf;
}

int
hash_file(const char *path, uint8_t hash[HASH_LEN])
{
        static uint8_t buf[65536];
        SHA2_CTX ctx;
        ssize_t n;
        int fd, error;

        if ((fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) == -1)
                return -1;
        SHA256Init(&ctx);
        while ((n = read(fd, buf, sizeof(buf))) != 0) {
                if (n == -1) {
                        if (errno == EINTR)
                                continue;
                        error = errno;
                        close(fd);
                        errno = error;
                        return -1;
                }
                SHA256Update(&ctx, buf, (size_t)n);
        }
        close(fd);
        SHA256Final(hash, &ctx);
        return 0;
}

void
hash_mem(const void *p, size_t n, uint8_t hash[HASH_LEN])
{
        SHA2_CTX ctx;

        SHA256Init(&ctx);
        SHA256Update(&ctx, p, n);
        SHA256Final(hash, &ctx);
}

void
hash_hex(const uint8_t hash[HASH_LEN], char hex[HASH_HEX])
{
        int i;

        for (i = 0; i < HASH_LEN; i++)
                snprintf(hex + 2 * i, 3, "%02x", hash[i]);
}

int
hash_parse(const char *s, uint8_t hash[HASH_LEN])
{
        static const char digits[] = "0123456789abcdef";
        const char *p;
        int i, v = 0;

        for (i = 0; i < 2 * HASH_LEN; i++) {
                if (s[i] == '\0' || (p = strchr(digits, s[i])) == NULL)
                        return -1;
                v = v << 4 | (int)(p - digits);
                if (i & 1) {
                        hash[i / 2] = (uint8_t)v;
                        v = 0;
                }
        }
        return s[i] == '\0' ? 0 : -1;
}

/* A whole number, digits only, no more than max. */
int
parse_num(const char *s, int base, uint64_t max, uint64_t *vp)
{
        unsigned long long v;
        char *end;

        if (s == NULL || !isdigit((unsigned char)*s))
                return -1;
        errno = 0;
        v = strtoull(s, &end, base);
        if (errno != 0 || *end != '\0' || v > max)
                return -1;
        *vp = v;
        return 0;
}

/* A manifest's path: relative, and with no empty, "." or ".." part. */
int
path_ok(const char *p)
{
        size_t n;

        if (strlen(p) >= PATH_MAX - 64)
                return 0;
        for (;;) {
                n = strcspn(p, "/");
                if (n == 0 || (n == 1 && p[0] == '.') ||
                    (n == 2 && p[0] == '.' && p[1] == '.'))
                        return 0;
                if (p[n] == '\0')
                        return 1;
                p += n + 1;
        }
}

/* The directories above path, private ones where there are none. */
void
make_parents(const char *path)
{
        char *copy = xstrdup(path), *p;

        for (p = copy + 1; (p = strchr(p, '/')) != NULL; *p++ = '/') {
                *p = '\0';
                if (mkdir(copy, 0700) == -1 && errno != EEXIST)
                        die("%s: %s", copy, strerror(errno));
        }
        free(copy);
}

/* A small file, whole or not at all, and on the disk. */
void
write_file(const char *path, const void *data, size_t len)
{
        const char *p = data;
        char *tmp = xmalloc(strlen(path) + 5);
        ssize_t n;
        int fd;

        sprintf(tmp, "%s.tmp", path);
        if ((fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
            0644)) == -1)
                die("%s: %s", tmp, strerror(errno));
        while (len > 0) {
                if ((n = write(fd, p, len)) == -1) {
                        if (errno == EINTR)
                                continue;
                        die("%s: %s", tmp, strerror(errno));
                }
                p += n;
                len -= (size_t)n;
        }
        if (fsync(fd) == -1 || close(fd) == -1 || rename(tmp, path) == -1)
                die("%s: %s", path, strerror(errno));
        free(tmp);
}

int
copy_file(const char *from, const char *to, mode_t mode)
{
        static char buf[65536];
        ssize_t n, w, off;
        int in, out = -1, error;

        if ((in = open(from, O_RDONLY | O_CLOEXEC)) == -1)
                return -1;
        if ((out = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
            mode)) == -1)
                goto fail;
        while ((n = read(in, buf, sizeof(buf))) != 0) {
                if (n == -1) {
                        if (errno == EINTR)
                                continue;
                        goto fail;
                }
                for (off = 0; off < n; off += w)
                        if ((w = write(out, buf + off,
                            (size_t)(n - off))) == -1) {
                                if (errno != EINTR)
                                        goto fail;
                                w = 0;
                        }
        }
        if (fsync(out) == -1)
                goto fail;
        close(in);
        return close(out);
fail:
        error = errno;
        close(in);
        if (out != -1)
                close(out);
        errno = error;
        return -1;
}

/* path and what is under it; nothing there is no error. */
void
remove_tree(const char *path)
{
        struct dirent *de;
        struct stat st;
        char *sub;
        DIR *d;

        if (lstat(path, &st) == -1) {
                if (errno != ENOENT)
                        die("%s: %s", path, strerror(errno));
                return;
        }
        if (S_ISDIR(st.st_mode)) {
                if ((d = opendir(path)) == NULL)
                        die("%s: %s", path, strerror(errno));
                while ((de = readdir(d)) != NULL) {
                        if (strcmp(de->d_name, ".") == 0 ||
                            strcmp(de->d_name, "..") == 0)
                                continue;
                        sub = path_of(path, de->d_name);
                        remove_tree(sub);
                        free(sub);
                }
                closedir(d);
                if (rmdir(path) == -1)
                        die("%s: %s", path, strerror(errno));
        } else if (unlink(path) == -1)
                die("%s: %s", path, strerror(errno));
}

/* The next word of a line, ended with a NUL; NULL at its end. */
char *
next_word(char **linep)
{
        char *word = *linep, *end;

        if (word == NULL || *word == '\0')
                return NULL;
        if ((end = strchr(word, ' ')) != NULL)
                *end++ = '\0';
        *linep = end;
        return word;
}

/* Run prog with one or two arguments; whether it succeeded. */
int
run_prog(const char *prog, const char *a, const char *b)
{
        int status;
        pid_t pid;

        fflush(NULL);
        if ((pid = fork()) == -1)
                die("fork: %s", strerror(errno));
        if (pid == 0) {
                execl(prog, prog, a, b, (char *)NULL);
                _exit(127);
        }
        while (waitpid(pid, &status, 0) == -1)
                if (errno != EINTR)
                        die("wait: %s", strerror(errno));
        return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
