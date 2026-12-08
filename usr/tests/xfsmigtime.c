/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-08
 * SPDX-License-Identifier: MIT
 */

/* Timestamp probes for the stock and native XFS copy regression. */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

static int
parse_seconds(const char *str, time_t *value)
{
        char *end;
        long long seconds;

        errno = 0;
        seconds = strtoll(str, &end, 10);
        if (end == str || *end != '\0' || errno != 0)
                return -1;
        *value = (time_t)seconds;
        return 0;
}

static int
same_time(struct timespec a, struct timespec b)
{
        return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
}

int
main(int argc, char **argv)
{
        struct timespec times[2] = { { 0, 123456789 }, { 0, 987654321 } };
        struct stat before, after;

        if (argc != 5 || parse_seconds(argv[3], &times[0].tv_sec) != 0 ||
            parse_seconds(argv[4], &times[1].tv_sec) != 0) {
                fprintf(stderr, "usage: xfsmigtime set|seconds|reject path atime mtime\n");
                return 1;
        }
        const char *path = argv[2];

        if (strcmp(argv[1], "set") == 0) {
                if (utimensat(AT_FDCWD, path, times, AT_SYMLINK_NOFOLLOW) == 0)
                        return 0;
                perror(path);
                return 1;
        }
        if (lstat(path, &before) != 0) {
                perror(path);
                return 1;
        }
        if (strcmp(argv[1], "seconds") == 0) {
                times[0].tv_nsec = times[1].tv_nsec = 0;
                if (same_time(before.st_atim, times[0]) && same_time(before.st_mtim, times[1]))
                        return 0;
                fprintf(stderr, "%s: expected the copied whole-second timestamps\n", path);
                return 1;
        }
        if (strcmp(argv[1], "reject") == 0 &&
            utimensat(AT_FDCWD, path, times, AT_SYMLINK_NOFOLLOW) == -1 &&
            errno == EOVERFLOW && lstat(path, &after) == 0 &&
            same_time(before.st_atim, after.st_atim) &&
            same_time(before.st_mtim, after.st_mtim) &&
            same_time(before.st_ctim, after.st_ctim))
                return 0;
        fprintf(stderr, "%s: expected EOVERFLOW and unchanged timestamps\n", path);
        return 1;
}
