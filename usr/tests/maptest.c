/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-06
 * SPDX-License-Identifier: MIT
 */

/*
 * maptest FILE...: map each file read-only and compare the mapping with
 * what read() returns, whole and from a page offset, shared and private.
 * A private writable mapping must take the write without changing the
 * file, and a shared writable mapping of a read-only descriptor must be
 * refused. maptest -w FILE... writes through shared mappings instead;
 * see shared_write(). Prints "maptest: ok" and exits 0, or says what was
 * wrong and exits 1.
 */

#define _XOPEN_SOURCE 600

#include <sys/mman.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PAGE    4096

static int failures;

static void
fail(const char *file, const char *what)
{
        printf("maptest: %s: %s\n", file, what);
        failures++;
}

static unsigned char *
slurp(int fd, size_t size)
{
        unsigned char *buf = malloc(size);
        size_t done = 0;

        if (buf == NULL)
                return NULL;
        while (done < size) {
                ssize_t n = pread(fd, buf + done, size - done, (off_t)done);

                if (n <= 0) {
                        free(buf);
                        return NULL;
                }
                done += (size_t)n;
        }
        return buf;
}

static void
compare(const char *file, int fd, const unsigned char *want, size_t size,
    int prot, int flags, off_t off, const char *what)
{
        void *map;

        if ((size_t)off >= size)
                return;
        map = mmap(NULL, size - (size_t)off, prot, flags, fd, off);
        if (map == MAP_FAILED) {
                fail(file, what);
                return;
        }
        if (memcmp(map, want + off, size - (size_t)off) != 0)
                fail(file, what);
        munmap(map, size - (size_t)off);
}

static void
check(const char *file)
{
        struct stat st;
        unsigned char *want, *after;
        unsigned char *map;
        size_t size;
        int fd = open(file, O_RDONLY);

        if (fd < 0 || fstat(fd, &st) != 0 || st.st_size <= 0) {
                fail(file, "cannot open");
                if (fd >= 0)
                        close(fd);
                return;
        }
        size = (size_t)st.st_size;
        if ((want = slurp(fd, size)) == NULL) {
                fail(file, "read");
                close(fd);
                return;
        }
        compare(file, fd, want, size, PROT_READ, MAP_SHARED, 0, "shared");
        compare(file, fd, want, size, PROT_READ, MAP_PRIVATE, 0, "private");
        compare(file, fd, want, size, PROT_READ, MAP_SHARED, 3 * PAGE,
            "offset");

        map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
        if (map == MAP_FAILED) {
                fail(file, "private writable");
        } else {
                map[0] ^= 0xff;
                map[size - 1] ^= 0xff;
                if (map[0] == want[0] || map[size - 1] == want[size - 1])
                        fail(file, "private write lost");
                munmap(map, size);
                after = slurp(fd, size);
                if (after == NULL || memcmp(after, want, size) != 0)
                        fail(file, "private write reached the file");
                free(after);
        }

        errno = 0;
        map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map != MAP_FAILED) {
                fail(file, "shared writable mapping allowed");
                munmap(map, size);
        } else if (errno != EACCES) {
                fail(file, "shared writable mapping: wrong error");
        }
        free(want);
        close(fd);
}

/*
 * -w: write through a shared writable mapping. Every page gets
 * "mapped-NNNNNN\n" (its page number) at its start, as much of it as the
 * file holds; after fsync, read() must see each page and the rest of the
 * file unchanged. The first and last pages then get "second-NNNNNN\n"
 * through the same mapping, which the caller checks after an unmount.
 */
static void
shared_write(const char *file)
{
        struct stat st;
        unsigned char *want, *after, *map;
        size_t size;
        int fd = open(file, O_RDWR);

        if (fd < 0 || fstat(fd, &st) != 0 || st.st_size <= 0) {
                fail(file, "cannot open");
                if (fd >= 0)
                        close(fd);
                return;
        }
        size = (size_t)st.st_size;
        if ((want = slurp(fd, size)) == NULL) {
                fail(file, "read");
                close(fd);
                return;
        }
        map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) {
                fail(file, "shared writable mapping refused");
                free(want);
                close(fd);
                return;
        }
        for (size_t off = 0; off < size; off += PAGE) {
                char line[32];
                size_t n = (size_t)snprintf(line, sizeof(line), "mapped-%06zu\n",
                    off / PAGE);

                if (n > size - off)
                        n = size - off;
                memcpy(map + off, line, n);
                memcpy(want + off, line, n);
        }
        if (fsync(fd) != 0)
                fail(file, "fsync");
        after = slurp(fd, size);
        if (after == NULL || memcmp(after, want, size) != 0)
                fail(file, "shared write not in the file");
        free(after);
        for (size_t off = 0;; off = (size - 1) / PAGE * PAGE) {
                char line[32];
                size_t n = (size_t)snprintf(line, sizeof(line), "second-%06zu\n",
                    off / PAGE);

                if (n > size - off)
                        n = size - off;
                memcpy(map + off, line, n);
                if (off == (size - 1) / PAGE * PAGE)
                        break;
        }
        munmap(map, size);
        free(want);
        close(fd);
}

int
main(int argc, char **argv)
{
        int writes = argc > 1 && strcmp(argv[1], "-w") == 0;

        for (int i = 1 + writes; i < argc; i++) {
                if (writes)
                        shared_write(argv[i]);
                else
                        check(argv[i]);
        }
        if (argc < 2 + writes || failures != 0)
                return 1;
        printf("maptest: ok\n");
        return 0;
}
