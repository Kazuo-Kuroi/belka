/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

#define _XOPEN_SOURCE 700
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define CHECK(e)                                                        \
        do {                                                            \
                if (!(e))                                               \
                        errx(1, "isotest: line %d: %s", __LINE__, #e);    \
        } while (0)

int
main(int argc, char **argv)
{
        char longname[246], target[500], path[512];
        const char *deep = "a/b/c/d/e/f/g/h/i/j";
        struct stat st, hard, symlink;
        struct statvfs fs;
        struct dirent *de;
        DIR *dir;
        char *mapped;
        char byte;
        int fd, index = 0;

        CHECK(argc == 2 && chdir(argv[1]) == 0);
        CHECK(statvfs(".", &fs) == 0 && (fs.f_flag & ST_RDONLY) != 0 &&
            fs.f_bsize == 2048 && fs.f_bfree == 0);
        CHECK(stat("Mixed Case.txt", &st) == 0 && st.st_size == 8193);
        CHECK((st.st_mode & 07777) == 0640 && st.st_uid == 123 &&
            st.st_gid == 234 && st.st_mtime == 1700000000);
        CHECK(stat("Hard Link.txt", &hard) == 0 && hard.st_ino == st.st_ino &&
            hard.st_nlink == 2 && st.st_nlink == 2);
        CHECK(lstat("relative", &symlink) == 0 && S_ISLNK(symlink.st_mode));
        CHECK(stat("relative", &symlink) == 0 && symlink.st_ino == st.st_ino);
        CHECK(readlink("absolute", path, sizeof(path)) == 14 &&
            memcmp(path, "/absolute/path", 14) == 0);

        memset(longname, 'n', sizeof(longname) - 1);
        longname[sizeof(longname) - 1] = '\0';
        CHECK(stat(longname, &hard) == 0);
        memset(target, 'n', sizeof(longname) - 1);
        target[sizeof(longname) - 1] = '/';
        memset(target + sizeof(longname), 'm', 245);
        target[sizeof(longname) + 245] = '\0';
        CHECK(readlink("longlink", path, sizeof(path)) ==
            (ssize_t)strlen(target) && memcmp(target, path, strlen(target)) == 0);
        CHECK(stat("longlink", &hard) == 0 && hard.st_size != 0);

        fd = open("Mixed Case.txt", O_RDONLY);
        CHECK(fd >= 0);
        CHECK(pread(fd, &byte, 1, 8192) == 1 && byte == 'X');
        CHECK(pread(fd, &byte, 1, 8193) == 0);
        mapped = mmap(NULL, 12288, PROT_READ, MAP_PRIVATE, fd, 0);
        CHECK(mapped != MAP_FAILED && mapped[4096] == 0 &&
            mapped[8192] == 'X' && mapped[8193] == 0);
        CHECK(munmap(mapped, 12288) == 0 && close(fd) == 0);

        CHECK((dir = opendir("many")) != NULL);
        while ((de = readdir(dir)) != NULL)
                if (strncmp(de->d_name, "entry-", 6) == 0)
                        index++;
        CHECK(index == 96 && closedir(dir) == 0);
        CHECK(open("Mixed Case.txt", O_WRONLY) < 0 && errno == EROFS);
        CHECK(mkdir("newdir", 0777) < 0 && errno == EROFS);
        CHECK(unlink("relative") < 0 && errno == EROFS);
        CHECK(chdir(deep) == 0 && stat("leaf", &st) == 0);
        CHECK(getcwd(path, sizeof(path)) != NULL && strstr(path, deep) != NULL);
        CHECK(stat("../../../../../../../../../../Mixed Case.txt", &st) == 0);
        puts("isotest passed");
        return 0;
}
