/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * Self-tests for dosfs, on the images that tools/mkfat.sh builds: empty
 * FAT12 (vd4, 1 KB clusters), FAT16 (vd5, 512-byte clusters) and FAT32
 * (vd6, 8 KB clusters) volumes, and Limine's EFI image (vd7), written by
 * mtools, which is only read. Each writable volume is mounted, filled,
 * changed, unmounted, remounted and checked; what is left on it is
 * listed and checked by the host with fsck.fat (tools/check-fat.sh).
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/blkdev.h>
#include <sys/cred.h>
#include <sys/dirent.h>
#include <sys/errno.h>
#include <sys/file.h>
#include <sys/kmem.h>
#include <sys/param.h>
#include <sys/pathname.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vfs.h>
#include <sys/vnode.h>

#include "fs/dosfs/dosfs.h"

int selftest_dosfs(void);

static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("selftest: %s:%d: %s\n",                 \
                            __FILE__, __LINE__, #expr);                 \
                        failures++;                                     \
                }                                                       \
        } while (0)

static char *
P(char *buf, const char *mnt, const char *rel)
{
        snprintf(buf, MAXPATHLEN, "%s%s", mnt, rel);
        return buf;
}

static int
put(const char *path, const void *buf, size_t len, off_t off)
{
        struct vnode *vp;
        size_t resid;
        int error;

        if ((error = vn_open(path, FWRITE | FCREAT, 0644, &vp)) != 0)
                return error;
        error = vn_rdwr(UIO_WRITE, vp, (void *)(uintptr_t)buf, len, off, 0,
            &resid);
        (void)vn_close(vp, FWRITE);
        if (error == 0 && resid != 0)
                error = ENOSPC;
        return error;
}

static long
get(const char *path, void *buf, size_t len, off_t off)
{
        struct vnode *vp;
        size_t resid;
        int error;

        if ((error = vn_open(path, FREAD, 0, &vp)) != 0)
                return -error;
        error = vn_rdwr(UIO_READ, vp, buf, len, off, 0, &resid);
        (void)vn_close(vp, FREAD);
        return error != 0 ? -error : (long)(len - resid);
}

static int
same(const char *path, const char *want)
{
        char buf[256];
        long n = get(path, buf, sizeof(buf), 0);

        return n == (long)strlen(want) && memcmp(buf, want, (size_t)n) == 0;
}

static unsigned char
pat(size_t i)
{
        return (unsigned char)((i * 7 + 3) % 95 + 32);
}

/*
 * The entries of directory path other than "." and ".."; with want
 * given, whether one is named exactly that (1, else 0) instead.
 */
static int
entries(const char *path, const char *want)
{
        char *buf = kmem_alloc(2048, KM_SLEEP);
        struct vnode *vp;
        struct iovec iov;
        struct uio uio;
        int eof = 0, n = 0, found = 0, guard = 0;

        if (lookupname(path, FOLLOW, &vp) != 0) {
                kmem_free(buf, 2048);
                return -1;
        }
        uio.uio_offset = 0;
        while (!eof && guard++ < 10000) {
                size_t used, pos = 0;

                iov.iov_base = buf;
                iov.iov_len = 2048;
                uio.uio_iov = &iov;
                uio.uio_iovcnt = 1;
                uio.uio_resid = 2048;
                uio.uio_segflg = UIO_SYSSPACE;
                uio.uio_limit = UIO_NOLIMIT;
                uio.uio_rw = UIO_READ;
                if (VOP_READDIR(vp, &uio, &eof, kcred) != 0) {
                        n = -1;
                        break;
                }
                used = 2048 - (size_t)uio.uio_resid;
                while (pos < used) {
                        struct dirent *d = (struct dirent *)(void *)(buf + pos);

                        if (want != NULL && strcmp(d->d_name, want) == 0)
                                found = 1;
                        if (strcmp(d->d_name, ".") != 0 &&
                            strcmp(d->d_name, "..") != 0)
                                n++;
                        pos += d->d_reclen;
                }
        }
        VN_RELE(vp);
        kmem_free(buf, 2048);
        return want != NULL ? found : n;
}

static uint64_t
nfree(const char *mnt)
{
        struct statvfs sv;

        return vfs_statvfs_path(mnt, &sv) == 0 ? sv.f_bfree : 0;
}

/* Whether two paths are the same file. */
static int
same_file(const char *a, const char *b)
{
        struct vnode *va, *vb;
        int r = 0;

        if (lookupname(a, FOLLOW, &va) != 0)
                return 0;
        if (lookupname(b, FOLLOW, &vb) == 0) {
                r = va == vb;
                VN_RELE(vb);
        }
        VN_RELE(va);
        return r;
}

/* Long names, short ones, case, and names FAT cannot hold. */
static void
test_names(const char *mnt)
{
        char p[MAXPATHLEN], q[MAXPATHLEN];
        char *longnm = kmem_alloc(300, KM_SLEEP);
        struct vnode *vp;
        struct vattr va;

        CHECK(put(P(p, mnt, "/hello.txt"), "hello", 5, 0) == 0);
        CHECK(entries(mnt, "hello.txt") == 1);          /* its case kept */
        CHECK(same(P(p, mnt, "/HELLO.TXT"), "hello"));
        CHECK(same_file(P(p, mnt, "/hello.txt"), P(q, mnt, "/Hello.Txt")));
        CHECK(put(P(p, mnt, "/README"), "upper", 5, 0) == 0);
        CHECK(entries(mnt, "README") == 1);
        CHECK(put(P(p, mnt, "/Long File Name.text"), "long", 4, 0) == 0);
        CHECK(entries(mnt, "Long File Name.text") == 1);
        CHECK(same(P(p, mnt, "/long file name.TEXT"), "long"));
        CHECK(same(P(p, mnt, "/LONGFI~1.TEX"), "long"));
        CHECK(put(P(p, mnt, "/MixedCase.Txt"), "mixed", 5, 0) == 0);
        CHECK(entries(mnt, "MixedCase.Txt") == 1);
        CHECK(put(P(p, mnt, "/na\xc3\xafve-\xe6\x97\xa5\xe6\x9c\xac.txt"),
            "utf8", 4, 0) == 0);
        CHECK(entries(mnt, "na\xc3\xafve-\xe6\x97\xa5\xe6\x9c\xac.txt") == 1);
        /* Two long names with the same basis get different tails. */
        CHECK(put(P(p, mnt, "/abcdefghij.txt"), "1", 1, 0) == 0);
        CHECK(put(P(p, mnt, "/abcdefghik.txt"), "2", 1, 0) == 0);
        CHECK(same(P(p, mnt, "/ABCDEF~1.TXT"), "1"));
        CHECK(same(P(p, mnt, "/ABCDEF~2.TXT"), "2"));
        CHECK(vn_open(P(p, mnt, "/HELLO.txt"), FWRITE | FCREAT | FEXCL, 0644,
            &vp) == EEXIST);
        /* What FAT cannot hold. */
        CHECK(put(P(p, mnt, "/a:b"), "x", 1, 0) == EINVAL);
        CHECK(put(P(p, mnt, "/trail."), "x", 1, 0) == EINVAL);
        CHECK(put(P(p, mnt, "/q?"), "x", 1, 0) == EINVAL);
        memset(longnm, 'n', 257);
        longnm[0] = '/';
        longnm[256] = '\0';
        CHECK(put(P(p, mnt, longnm), "255", 3, 0) == 0);
        CHECK(same(P(p, mnt, longnm), "255"));
        longnm[256] = 'n';
        longnm[257] = '\0';
        CHECK(put(P(p, mnt, longnm), "256", 3, 0) == ENAMETOOLONG);
        longnm[256] = '\0';
        CHECK(vn_remove(P(p, mnt, longnm)) == 0);
        kmem_free(longnm, 300);
        CHECK(vn_link(P(p, mnt, "/hello.txt"), P(q, mnt, "/hard")) == EPERM);
        CHECK(vn_symlink("hello.txt", P(p, mnt, "/sym")) == EPERM);
        /* chmod: the read-only attribute. */
        CHECK(lookupname(P(p, mnt, "/hello.txt"), FOLLOW, &vp) == 0);
        CHECK(vn_chmod(vp, 0444) == 0);
        CHECK(vn_stat(P(p, mnt, "/hello.txt"), FOLLOW, &va) == 0 &&
            va.va_mode == 0444 && va.va_uid == 0 && va.va_nlink == 1);
        CHECK(vn_chmod(vp, 0644) == 0);
        CHECK(vn_chown(vp, 100, 100) == EPERM);
        VN_RELE(vp);
        CHECK(vn_stat(P(p, mnt, "/hello.txt"), FOLLOW, &va) == 0 &&
            va.va_mode == 0644 && va.va_size == 5);
        /* A rename that changes only the case. */
        CHECK(vn_rename(P(p, mnt, "/hello.txt"), P(q, mnt, "/Hello.TXT")) ==
            0);
        CHECK(entries(mnt, "Hello.TXT") == 1 && entries(mnt, "hello.txt") ==
            0);
        CHECK(same(P(p, mnt, "/hello.txt"), "hello"));
        CHECK(vn_remove(P(p, mnt, "/Hello.TXT")) == 0);
        CHECK(vn_remove(P(p, mnt, "/README")) == 0);
        CHECK(vn_remove(P(p, mnt, "/MixedCase.Txt")) == 0);
        CHECK(vn_remove(P(p, mnt, "/abcdefghij.txt")) == 0);
        CHECK(vn_remove(P(p, mnt, "/abcdefghik.txt")) == 0);
        CHECK(vn_remove(P(p, mnt, "/hello.txt")) == ENOENT);
}

/* Data across clusters and pages, growing, gaps, truncation. */
static void
test_data(const char *mnt)
{
        const size_t big = 300000;
        unsigned char *b = kmem_alloc(big + 20000, KM_SLEEP);
        char p[MAXPATHLEN];
        int ok;

        for (size_t i = 0; i < big; i++)
                b[i] = pat(i);
        CHECK(put(P(p, mnt, "/big.bin"), b, big, 0) == 0);
        memset(b, 0, big);
        CHECK(get(P(p, mnt, "/big.bin"), b, big + 100, 0) == (long)big);
        ok = 1;
        for (size_t i = 0; i < big && ok; i++)
                ok = b[i] == pat(i);
        CHECK(ok);
        /* Overwrite across a page and cluster boundary. */
        CHECK(put(P(p, mnt, "/big.bin"), "XXXXXXXXXX", 10, 4091) == 0);
        CHECK(get(P(p, mnt, "/big.bin"), b, 20, 4086) == 20);
        CHECK(b[4] == pat(4090) &&
            memcmp(b + 5, "XXXXXXXXXX", 10) == 0 && b[15] == pat(4101));
        /* A write past the end leaves zeroes between. */
        CHECK(put(P(p, mnt, "/big.bin"), "END", 3, (off_t)big + 10000) == 0);
        CHECK(get(P(p, mnt, "/big.bin"), b, 20000, (off_t)big - 5) ==
            10008);
        ok = b[0] == pat(big - 5) && memcmp(b + 10005, "END", 3) == 0;
        for (size_t i = 5; i < 10005 && ok; i++)
                ok = b[i] == 0;
        CHECK(ok);
        /* Cut, then grown: the cut bytes are zero. */
        CHECK(vn_truncate(P(p, mnt, "/big.bin"), 5000) == 0);
        CHECK(vn_truncate(P(p, mnt, "/big.bin"), 70000) == 0);
        ok = get(P(p, mnt, "/big.bin"), b, 80000, 0) == 70000;
        for (size_t i = 0; i < 70000 && ok; i++)
                ok = b[i] == (i >= 5000 ? 0 : i >= 4091 && i < 4101 ?
                    'X' : pat(i));
        CHECK(ok);
        CHECK(vn_truncate(P(p, mnt, "/big.bin"), 0) == 0);
        CHECK(get(P(p, mnt, "/big.bin"), b, 10, 0) == 0);
        CHECK(vn_remove(P(p, mnt, "/big.bin")) == 0);
        kmem_free(b, big + 20000);
}

/* Directories: nesting, growth, renames, removal. */
static void
test_dirs(const char *mnt)
{
        char p[MAXPATHLEN], q[MAXPATHLEN];
        int ok;

        CHECK(vn_mkdir(P(p, mnt, "/d"), 0755) == 0);
        CHECK(vn_mkdir(P(p, mnt, "/d/e"), 0755) == 0);
        CHECK(vn_mkdir(P(p, mnt, "/d"), 0755) == EEXIST);
        CHECK(put(P(p, mnt, "/d/e/f"), "f", 1, 0) == 0);
        CHECK(vn_rmdir(P(p, mnt, "/d")) == ENOTEMPTY);
        CHECK(vn_rename(P(p, mnt, "/d"), P(q, mnt, "/d/e/x")) == EINVAL);
        CHECK(vn_rename(P(p, mnt, "/d/e"), P(q, mnt, "/Moved Directory")) ==
            0);
        CHECK(same(P(p, mnt, "/moved directory/f"), "f"));
        CHECK(same_file(P(p, mnt, "/Moved Directory/.."), mnt));
        CHECK(vn_rename(P(p, mnt, "/Moved Directory/f"), P(q, mnt, "/d/g")) ==
            0);
        CHECK(same(P(p, mnt, "/d/g"), "f"));
        CHECK(entries(P(p, mnt, "/Moved Directory"), NULL) == 0);
        /* Over a file: the old one goes. */
        CHECK(put(P(p, mnt, "/d/h"), "h", 1, 0) == 0);
        CHECK(vn_rename(P(p, mnt, "/d/h"), P(q, mnt, "/d/g")) == 0);
        CHECK(same(P(p, mnt, "/d/g"), "h"));
        CHECK(entries(P(p, mnt, "/d"), NULL) == 1);
        /* Over an empty directory, and back under /d. */
        CHECK(vn_mkdir(P(p, mnt, "/d/empty"), 0755) == 0);
        CHECK(vn_rename(P(p, mnt, "/Moved Directory"), P(q, mnt,
            "/d/empty")) == 0);
        CHECK(same_file(P(p, mnt, "/d/empty/.."), P(q, mnt, "/d")));
        CHECK(vn_rmdir(P(p, mnt, "/d/empty")) == 0);
        /* Enough entries to take several clusters. */
        CHECK(vn_mkdir(P(p, mnt, "/many"), 0755) == 0);
        ok = 1;
        for (int i = 0; i < 300 && ok; i++) {
                char n[64];

                snprintf(n, sizeof(n), "%s/many/entry number %03d", mnt, i);
                ok = put(n, n, strlen(n), 0) == 0;
        }
        CHECK(ok);
        CHECK(entries(P(p, mnt, "/many"), NULL) == 300);
        ok = 1;
        for (int i = 0; i < 300 && ok; i += 2) {
                char n[64];

                snprintf(n, sizeof(n), "%s/many/entry number %03d", mnt, i);
                ok = vn_remove(n) == 0;
        }
        CHECK(ok);
        CHECK(entries(P(p, mnt, "/many"), NULL) == 150);
        {
                char n[64];

                snprintf(n, sizeof(n), "%s/many/entry number 123", mnt);
                CHECK(same(n, n));
        }
}

/* A file removed while open stays readable; its clusters come back. */
static void
test_open_remove(const char *mnt)
{
        char p[MAXPATHLEN], buf[8];
        uint64_t before = nfree(mnt);
        struct vnode *vp;
        size_t resid;
        char *data = kmem_alloc(40000, KM_SLEEP);

        memset(data, 'r', 40000);
        CHECK(put(P(p, mnt, "/removed"), data, 40000, 0) == 0);
        CHECK(nfree(mnt) < before);
        CHECK(vn_open(P(p, mnt, "/removed"), FREAD, 0, &vp) == 0);
        CHECK(vn_remove(P(p, mnt, "/removed")) == 0);
        CHECK(get(P(p, mnt, "/removed"), buf, 1, 0) == -ENOENT);
        /* A new file in its slot is not taken for it. */
        CHECK(put(P(p, mnt, "/removed"), "new", 3, 0) == 0);
        CHECK(vn_rdwr(UIO_READ, vp, buf, 8, 39990, 0, &resid) == 0 &&
            resid == 0 && memcmp(buf, "rrrrrrrr", 8) == 0);
        CHECK(vfs_unmount(mnt) == EBUSY);
        (void)vn_close(vp, FREAD);
        CHECK(vn_remove(P(p, mnt, "/removed")) == 0);
        CHECK(nfree(mnt) == before);
        kmem_free(data, 40000);
}

/* FAT12 and FAT16's root has room for so many entries, and no more. */
static void
test_root_full(const char *mnt)
{
        char n[64];
        int made = 0, error = 0;

        while (made < 1000) {
                snprintf(n, sizeof(n), "%s/F%04d", mnt, made);
                if ((error = put(n, "", 0, 0)) != 0)
                        break;
                made++;
        }
        CHECK(error == ENOSPC);
        CHECK(made > 400 && made < 512);
        for (int i = 0; i < made; i++) {
                snprintf(n, sizeof(n), "%s/F%04d", mnt, i);
                CHECK(vn_remove(n) == 0);
        }
}

static void
test_volume(const char *dev, const char *mnt, int rootfull)
{
        struct dosfs_args args = { dev, 0 }, roargs = { dev, 1 };
        char p[MAXPATHLEN];
        uint64_t free0;

        CHECK(vn_mkdir(mnt, 0755) == 0);
        CHECK(vfs_mount("dosfs", mnt, &args) == 0);
        CHECK(entries(mnt, NULL) == 0);
        CHECK(entries(mnt, ".") == 1 && entries(mnt, "..") == 1);
        free0 = nfree(mnt);
        test_names(mnt);
        test_data(mnt);
        test_dirs(mnt);
        test_open_remove(mnt);
        if (rootfull)
                test_root_full(mnt);

        /* Left for the host to read back. */
        CHECK(put(P(p, mnt, "/persist.txt"), "written by belka", 16, 0) == 0);
        CHECK(vn_mkdir(P(p, mnt, "/Long Directory Name"), 0755) == 0);
        CHECK(put(P(p, mnt, "/Long Directory Name/inner file.txt"), "inner", 5,
            0) == 0);

        /* Through the disk: unmount, mount again, read. */
        CHECK(vfs_unmount(mnt) == 0);
        CHECK(vfs_mount("dosfs", mnt, &args) == 0);
        CHECK(same(P(p, mnt, "/PERSIST.TXT"), "written by belka"));
        CHECK(same(P(p, mnt, "/long directory name/Inner File.txt"),
            "inner"));
        CHECK(same(P(p, mnt, "/d/g"), "h"));
        CHECK(entries(P(p, mnt, "/many"), NULL) == 150);
        CHECK(nfree(mnt) < free0);
        CHECK(vfs_unmount(mnt) == 0);

        /* Read-only. */
        CHECK(vfs_mount("dosfs", mnt, &roargs) == 0);
        CHECK(same(P(p, mnt, "/persist.txt"), "written by belka"));
        CHECK(put(P(p, mnt, "/nope"), "x", 1, 0) == EROFS);
        CHECK(vn_mkdir(P(p, mnt, "/nope"), 0755) == EROFS);
        CHECK(vfs_unmount(mnt) == 0);
        CHECK(vn_rmdir(mnt) == 0);
}

/* Limine's image, written by mtools: names and data, read only. */
static void
test_foreign(const char *dev, const char *mnt)
{
        struct dosfs_args roargs = { dev, 1 };
        char p[MAXPATHLEN], q[MAXPATHLEN], mz[2];
        struct vattr va;

        CHECK(vn_mkdir(mnt, 0755) == 0);
        CHECK(vfs_mount("dosfs", mnt, &roargs) == 0);
        CHECK(entries(P(p, mnt, "/EFI/BOOT"), "BOOTX64.EFI") == 1);
        CHECK(entries(P(p, mnt, "/EFI/BOOT"), "BOOTLOONGARCH64.EFI") == 1);
        CHECK(entries(P(p, mnt, "/EFI/BOOT"), NULL) >= 2);
        CHECK(get(P(p, mnt, "/efi/boot/bootx64.efi"), mz, 2, 0) == 2 &&
            mz[0] == 'M' && mz[1] == 'Z');
        CHECK(vn_stat(P(p, mnt, "/EFI/BOOT/BOOTX64.EFI"), FOLLOW, &va) == 0 &&
            va.va_size > 4096 && va.va_type == VREG);
        CHECK(same_file(P(p, mnt, "/EFI/BOOT/BOOTLOONGARCH64.EFI"),
            P(q, mnt, "/efi/boot/bootlo~1.efi")));
        CHECK(same_file(P(p, mnt, "/EFI/BOOT/../.."), mnt));
        CHECK(vfs_unmount(mnt) == 0);
        CHECK(vn_rmdir(mnt) == 0);
}

int
selftest_dosfs(void)
{
        failures = 0;
        if (blkdev_lookup("vd4") == NULL || blkdev_lookup("vd5") == NULL ||
            blkdev_lookup("vd6") == NULL || blkdev_lookup("vd7") == NULL) {
                printf("selftest: dosfs: test disks vd4 to vd7 missing\n");
                return 1;
        }
        {
                struct dosfs_args args = { "vd0", 0 };

                CHECK(vfs_mount("dosfs", "/", &args) != 0); /* not FAT */
        }
        test_volume("vd4", "/fat12", 1);
        test_volume("vd5", "/fat16", 1);
        test_volume("vd6", "/fat32", 0);
        test_foreign("vd7", "/limine");
        return failures;
}
