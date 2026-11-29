/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * dosfs directories: entries, long names, and short names made for them.
 *
 * A directory is a run of 32-byte entries: the clusters of its chain, or
 * for FAT12 and FAT16's root a fixed region before the clusters. An
 * entry is free if its first byte is 0xe5, and it and all after it are
 * if that byte is 0. A long name is a run of entries before its short
 * entry, last part first, each with the short name's checksum; a run
 * that does not match its short entry is ignored, and the short name
 * stands.
 *
 * Names are UTF-8 here and UTF-16 on disk. They are compared without
 * regard to the case of ASCII letters, as Windows compares them, against
 * the long name and the short one alike. A short name's bytes above
 * 0x7f, in some DOS code page, are taken as Latin-1.
 *
 * A name that fits 8.3 (in one case per part) gets a short entry alone,
 * its case kept in the entry's NT bits. Any other gets a long name and a
 * short one made from it with a numeric tail (FOOBAR~1.TXT).
 *
 * dm_lock is held throughout.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/buf.h>
#include <sys/dirent.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include "fs/dosfs/dosfs.h"

#define DOS_MAXDIRSIZE  (65536u * DOS_DIRENT_SIZE)     /* the most entries */

/* The sector holding byte off of directory dp, and off's place there. */
static int
dir_sec(struct dosnode *dp, uint32_t off, uint32_t *sec, uint32_t *secoff)
{
        struct dosmount *dm = dp->d_mnt;
        uint32_t cl;
        int error;

        if (dp->d_start == 0) {
                if (off >= dm->dm_rootents * DOS_DIRENT_SIZE)
                        return ENOENT;
                *sec = dm->dm_rootsec + off / dm->dm_secsize;
                *secoff = off % dm->dm_secsize;
                return 0;
        }
        if (off >= DOS_MAXDIRSIZE)
                return ENOENT;
        if ((error = dosfs_bmap(dp, off / dm->dm_csize, &cl)) != 0)
                return error;
        *sec = (uint32_t)dosfs_clsec(dm, cl) + off % dm->dm_csize /
            dm->dm_secsize;
        *secoff = off % dm->dm_secsize;
        return 0;
}

/*
 * The same for the directory whose first cluster is dirclust (0: the
 * FAT12 or FAT16 root), without its node: a file's entry, found from the
 * file.
 */
int
dosfs_entsec(struct dosmount *dm, uint32_t dirclust, uint32_t off,
    uint32_t *sec, uint32_t *secoff)
{
        uint32_t cl = dirclust;
        int error;

        if (dirclust == 0) {
                if (off >= dm->dm_rootents * DOS_DIRENT_SIZE)
                        return ENOENT;
                *sec = dm->dm_rootsec + off / dm->dm_secsize;
                *secoff = off % dm->dm_secsize;
                return 0;
        }
        for (uint32_t n = off / dm->dm_csize; n > 0; n--) {
                uint32_t next;

                if ((error = dosfs_fat_get(dm, cl, &next)) != 0)
                        return error;
                if (dosfs_is_eoc(dm, next) || next < DOS_CLUST_FIRST ||
                    next > dm->dm_maxclust)
                        return EIO;
                cl = next;
        }
        *sec = (uint32_t)dosfs_clsec(dm, cl) + off % dm->dm_csize /
            dm->dm_secsize;
        *secoff = off % dm->dm_secsize;
        return 0;
}

/* A cursor over a directory's entries, holding the sector it is in. */
struct dircur {
        struct dosnode  *c_dp;
        struct buf      *c_bp;
        uint32_t        c_base;         /* c_bp's first byte's offset */
};

static void
cur_done(struct dircur *c)
{
        if (c->c_bp != NULL)
                brelse(c->c_bp);
        c->c_bp = NULL;
}

/* The entry at off; ENOENT past the directory's end. */
static int
cur_entry(struct dircur *c, uint32_t off, const struct dos_dirent **dep)
{
        uint32_t ss = c->c_dp->d_mnt->dm_secsize, sec, secoff;
        int error;

        if (c->c_bp == NULL || off < c->c_base || off >= c->c_base + ss) {
                cur_done(c);
                if ((error = dir_sec(c->c_dp, off, &sec, &secoff)) != 0 ||
                    (error = dosfs_bread(c->c_dp->d_mnt, sec, &c->c_bp)) != 0) {
                        c->c_bp = NULL;
                        return error;
                }
                c->c_base = off - secoff;
        }
        *dep = (const struct dos_dirent *)(const void *)
            ((const char *)c->c_bp->b_data + (off - c->c_base));
        return 0;
}

/* Change the entry at off of dp: its first byte, or all of it. */
static int
dir_write(struct dosnode *dp, uint32_t off, const struct dos_dirent *de,
    int first)
{
        struct dosmount *dm = dp->d_mnt;
        uint32_t sec, secoff;
        struct buf *bp;
        int error;

        if ((error = dir_sec(dp, off, &sec, &secoff)) != 0 ||
            (error = dosfs_bread(dm, sec, &bp)) != 0)
                return error;
        if (first >= 0)
                ((uint8_t *)bp->b_data)[secoff] = (uint8_t)first;
        else
                memcpy((char *)bp->b_data + secoff, de, DOS_DIRENT_SIZE);
        bdwrite(bp);
        return 0;
}

/* The checksum of a short name, which its long name entries carry. */
static uint8_t
lfn_checksum(const uint8_t name[11])
{
        uint8_t sum = 0;

        for (int i = 0; i < 11; i++)
                sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + name[i]);
        return sum;
}

/* The 13 UTF-16 units of a long name entry, into u. */
static void
lfn_units(const uint8_t *e, uint16_t u[LFN_CHARS])
{
        for (int i = 0; i < 5; i++)
                u[i] = dosfs_le16(e + LFN_NAME1 + 2 * i);
        for (int i = 0; i < 6; i++)
                u[5 + i] = dosfs_le16(e + LFN_NAME2 + 2 * i);
        for (int i = 0; i < 2; i++)
                u[11 + i] = dosfs_le16(e + LFN_NAME3 + 2 * i);
}

/* Code point c as UTF-8 at s; its length. */
static size_t
utf8_put(char *s, uint32_t c)
{
        if (c < 0x80) {
                s[0] = (char)c;
                return 1;
        }
        if (c < 0x800) {
                s[0] = (char)(0xc0 | c >> 6);
                s[1] = (char)(0x80 | (c & 0x3f));
                return 2;
        }
        if (c < 0x10000) {
                s[0] = (char)(0xe0 | c >> 12);
                s[1] = (char)(0x80 | (c >> 6 & 0x3f));
                s[2] = (char)(0x80 | (c & 0x3f));
                return 3;
        }
        s[0] = (char)(0xf0 | c >> 18);
        s[1] = (char)(0x80 | (c >> 12 & 0x3f));
        s[2] = (char)(0x80 | (c >> 6 & 0x3f));
        s[3] = (char)(0x80 | (c & 0x3f));
        return 4;
}

/* n UTF-16 units as UTF-8 into s (DOS_MAXNAMBYTES + 1); its length. */
static size_t
utf16_to_utf8(const uint16_t *u, size_t n, char *s)
{
        size_t len = 0;

        for (size_t i = 0; i < n; i++) {
                uint32_t c = u[i];

                if (c >= 0xd800 && c < 0xdc00 && i + 1 < n &&
                    u[i + 1] >= 0xdc00 && u[i + 1] < 0xe000) {
                        c = 0x10000 + ((c - 0xd800) << 10) +
                            (u[i + 1] - 0xdc00);
                        i++;
                } else if (c >= 0xd800 && c < 0xe000) {
                        c = 0xfffd;
                }
                if (len + 4 > DOS_MAXNAMBYTES)
                        break;
                len += utf8_put(s + len, c);
        }
        s[len] = '\0';
        return len;
}

/*
 * UTF-8 name nm as UTF-16 into u (DOS_MAXNAMLEN units); the number of
 * units, or -1 if it is not UTF-8 or too long.
 */
static int
utf8_to_utf16(const char *nm, uint16_t *u)
{
        const uint8_t *s = (const uint8_t *)nm;
        int n = 0;

        while (*s != 0) {
                uint32_t c;
                int more;

                if (s[0] < 0x80) {
                        c = s[0];
                        more = 0;
                } else if ((s[0] & 0xe0) == 0xc0) {
                        c = s[0] & 0x1f;
                        more = 1;
                } else if ((s[0] & 0xf0) == 0xe0) {
                        c = s[0] & 0x0f;
                        more = 2;
                } else if ((s[0] & 0xf8) == 0xf0) {
                        c = s[0] & 0x07;
                        more = 3;
                } else {
                        return -1;
                }
                s++;
                for (int i = 0; i < more; i++, s++) {
                        if ((*s & 0xc0) != 0x80)
                                return -1;
                        c = c << 6 | (*s & 0x3f);
                }
                if ((more == 1 && c < 0x80) || (more == 2 && c < 0x800) ||
                    (more == 3 && c < 0x10000) || c > 0x10ffff ||
                    (c >= 0xd800 && c < 0xe000))
                        return -1;      /* overlong, or a surrogate */
                if (c >= 0x10000) {
                        if (n + 2 > DOS_MAXNAMLEN)
                                return -1;
                        c -= 0x10000;
                        u[n++] = (uint16_t)(0xd800 + (c >> 10));
                        u[n++] = (uint16_t)(0xdc00 + (c & 0x3ff));
                } else {
                        if (n + 1 > DOS_MAXNAMLEN)
                                return -1;
                        u[n++] = (uint16_t)c;
                }
        }
        return n;
}

/* A short entry's name as it is shown: NAME.EXT, its NT case applied. */
static size_t
short_name(const struct dos_dirent *de, char *s)
{
        size_t len = 0;
        int b, e;

        for (b = 8; b > 0 && de->de_name[b - 1] == ' '; b--)
                continue;
        for (e = 11; e > 8 && de->de_name[e - 1] == ' '; e--)
                continue;
        for (int i = 0; i < e; i++) {
                uint8_t c = de->de_name[i];

                if (i == b && i < 8) {
                        i = 7;          /* on to the extension */
                        continue;
                }
                if (i == 8)
                        s[len++] = '.';
                if (i == 0 && c == DOS_DE_KANJI)
                        c = 0xe5;
                if (c >= 'A' && c <= 'Z' && (de->de_ntres &
                    (i < 8 ? DOS_NTRES_LCBASE : DOS_NTRES_LCEXT)) != 0)
                        c = (uint8_t)(c - 'A' + 'a');
                len += utf8_put(s + len, c);
        }
        s[len] = '\0';
        return len;
}

/*
 * The next live entry of dp at or after *offp, with its name, and *offp
 * moved past it. ENOENT at the end. Volume labels are passed over.
 */
int
dosfs_dirnext(struct dosnode *dp, uint32_t *offp, struct dos_found *f)
{
        struct dircur c = { dp, NULL, 0 };
        uint16_t *units = kmem_alloc(DOS_MAXLFN * LFN_CHARS * sizeof(uint16_t),
            KM_SLEEP);
        uint32_t off = *offp, lfnfirst = 0;
        int lfnord = 0, lfnn = 0, error;
        uint8_t lfnsum = 0;

        for (;; off += DOS_DIRENT_SIZE) {
                const struct dos_dirent *de;
                const uint8_t *e;

                if ((error = cur_entry(&c, off, &de)) != 0)
                        break;
                e = (const uint8_t *)de;
                if (de->de_name[0] == DOS_DE_END) {
                        error = ENOENT;
                        break;
                }
                if (de->de_name[0] == DOS_DE_FREE) {
                        lfnord = 0;
                        continue;
                }
                if ((de->de_attr & DOS_ATTR_LFN_MASK) == DOS_ATTR_LFN) {
                        int ord = e[LFN_ORD] & 0x1f;

                        if ((e[LFN_ORD] & LFN_LAST) != 0 && ord >= 1 &&
                            ord <= DOS_MAXLFN) {
                                lfnn = ord;
                                lfnsum = e[LFN_CHKSUM];
                                lfnfirst = off;
                        } else if (lfnord == 0 || ord != lfnord - 1 ||
                            e[LFN_CHKSUM] != lfnsum) {
                                lfnord = 0;
                                continue;
                        }
                        lfnord = ord;
                        lfn_units(e, units + (ord - 1) * LFN_CHARS);
                        continue;
                }
                if ((de->de_attr & DOS_ATTR_VOLUME) != 0) {
                        lfnord = 0;
                        continue;
                }
                f->fd_de = *de;
                f->fd_off = off;
                f->fd_first = off;
                if (lfnord == 1 && lfn_checksum(de->de_name) == lfnsum) {
                        size_t n = 0;

                        while (n < (size_t)lfnn * LFN_CHARS && units[n] != 0)
                                n++;
                        f->fd_namelen = utf16_to_utf8(units, n, f->fd_name);
                        f->fd_first = lfnfirst;
                }
                if (f->fd_first == off || f->fd_namelen == 0)
                        f->fd_namelen = short_name(de, f->fd_name);
                *offp = off + DOS_DIRENT_SIZE;
                error = 0;
                break;
        }
        cur_done(&c);
        kmem_free(units, DOS_MAXLFN * LFN_CHARS * sizeof(uint16_t));
        if (error == ENOENT)
                *offp = off;
        return error;
}

/* Whether c is one of the characters of set. */
static int
in_set(int c, const char *set)
{
        for (; *set != '\0'; set++)
                if ((unsigned char)*set == c)
                        return 1;
        return 0;
}

/* The last dot in s, or NULL. */
static const char *
last_dot(const char *s)
{
        const char *d = NULL;

        for (; *s != '\0'; s++)
                if (*s == '.')
                        d = s;
        return d;
}

static int
fold(int c)
{
        return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c;
}

/* Two names equal but for the case of ASCII letters. */
static int
name_eq(const char *a, const char *b)
{
        for (; *a != '\0' && fold((unsigned char)*a) ==
            fold((unsigned char)*b); a++, b++)
                continue;
        return *a == '\0' && *b == '\0';
}

/* Entry nm of dp, as its long or its short name. ENOENT if none. */
int
dosfs_dirlook(struct dosnode *dp, const char *nm, struct dos_found *f)
{
        char *sn = kmem_alloc(32, KM_SLEEP);
        uint32_t off = 0;
        int error;

        while ((error = dosfs_dirnext(dp, &off, f)) == 0) {
                if (name_eq(nm, f->fd_name))
                        break;
                (void)short_name(&f->fd_de, sn);
                if (name_eq(nm, sn))
                        break;
        }
        kmem_free(sn, 32);
        return error;
}

/* Whether name nm may be a file's: EINVAL, ENAMETOOLONG, or 0. */
int
dosfs_namecheck(const char *nm)
{
        uint16_t *u = kmem_alloc(DOS_MAXNAMLEN * sizeof(uint16_t), KM_SLEEP);
        size_t len = strlen(nm);
        int n = utf8_to_utf16(nm, u), error = 0;

        kmem_free(u, DOS_MAXNAMLEN * sizeof(uint16_t));
        if (n < 0)
                return len > DOS_MAXNAMLEN ? ENAMETOOLONG : EINVAL;
        if (n == 0)
                return EINVAL;
        for (const char *p = nm; *p != '\0'; p++) {
                unsigned char c = (unsigned char)*p;

                if (c < 0x20 || in_set(c, "\"*/:<>?\\|"))
                        error = EINVAL;
        }
        /* Windows drops trailing dots and spaces; refuse them instead. */
        if (nm[len - 1] == '.' || nm[len - 1] == ' ')
                error = EINVAL;
        return error;
}

/* Whether c may be in a short name as it is. */
static int
short_ok(int c)
{
        return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            (c >= 0x80 && c <= 0xff) || in_set(c, "!#$%&'()-@^_`{}~");
}

/*
 * Short name for nm into name (11 bytes, padded): as nm is, if it fits
 * 8.3 in one case per part (*ntres set for the lower-case ones;
 * returns 0), or the basis of a generated one (returns 1, with *blen the
 * length of its base part).
 */
static int
short_basis(const char *nm, uint8_t name[11], uint8_t *ntres, size_t *blen)
{
        const char *dot = last_dot(nm);
        size_t b = 0, e = 0;
        int lossy = 0, lower[2] = { 0, 0 }, upper[2] = { 0, 0 };
        const char *p;

        memset(name, ' ', 11);
        *ntres = 0;
        if (nm[0] == '.')
                lossy = 1;              /* a leading dot: never 8.3 */
        if (dot == nm)
                dot = NULL;
        for (p = nm; *p != '\0' && p != dot; p++) {
                int c = (unsigned char)*p;

                if (c == '.' || c == ' ') {
                        lossy = 1;      /* dropped */
                        continue;
                }
                if (c >= 'a' && c <= 'z')
                        lower[0] = 1;
                else if (c >= 'A' && c <= 'Z')
                        upper[0] = 1;
                c = fold(c);
                if (c >= 0x80 || !short_ok(c)) {
                        c = '_';
                        lossy = 1;
                        /* A multibyte character is one underscore. */
                        while ((p[1] & 0xc0) == 0x80)
                                p++;
                }
                if (b < 8)
                        name[b++] = (uint8_t)c;
                else
                        lossy = 1;
        }
        if (dot != NULL) {
                for (p = dot + 1; *p != '\0'; p++) {
                        int c = (unsigned char)*p;

                        if (c == ' ') {
                                lossy = 1;
                                continue;
                        }
                        if (c >= 'a' && c <= 'z')
                                lower[1] = 1;
                        else if (c >= 'A' && c <= 'Z')
                                upper[1] = 1;
                        c = fold(c);
                        if (c >= 0x80 || !short_ok(c)) {
                                c = '_';
                                lossy = 1;
                                while ((p[1] & 0xc0) == 0x80)
                                        p++;
                        }
                        if (e < 3)
                                name[8 + e++] = (uint8_t)c;
                        else
                                lossy = 1;
                }
        }
        if (b == 0) {
                name[0] = '_';
                b = 1;
                lossy = 1;
        }
        *blen = b;
        if (lossy || (lower[0] && upper[0]) || (lower[1] && upper[1]))
                return 1;
        if (lower[0])
                *ntres |= DOS_NTRES_LCBASE;
        if (lower[1])
                *ntres |= DOS_NTRES_LCEXT;
        return 0;
}

/* Whether some entry of dp has short name name; 1, 0, or -error. */
static int
short_taken(struct dosnode *dp, const uint8_t name[11])
{
        struct dircur c = { dp, NULL, 0 };
        int r = 0;

        for (uint32_t off = 0;; off += DOS_DIRENT_SIZE) {
                const struct dos_dirent *de;
                int error = cur_entry(&c, off, &de);

                if (error != 0) {
                        r = error == ENOENT ? 0 : -error;
                        break;
                }
                if (de->de_name[0] == DOS_DE_END)
                        break;
                if (de->de_name[0] == DOS_DE_FREE ||
                    (de->de_attr & DOS_ATTR_LFN_MASK) == DOS_ATTR_LFN)
                        continue;
                if (memcmp(de->de_name, name, 11) == 0) {
                        r = 1;
                        break;
                }
        }
        cur_done(&c);
        return r;
}

/* A unique short name from the basis: BASE~N. */
static int
short_unique(struct dosnode *dp, uint8_t name[11], size_t blen)
{
        uint8_t base[8];

        memcpy(base, name, 8);
        for (uint32_t n = 1; n < 1000000; n++) {
                char tail[8];
                int tl = snprintf(tail, sizeof(tail), "~%u", n), r;
                size_t keep = blen < (size_t)(8 - tl) ? blen : (size_t)(8 - tl);

                memset(name, ' ', 8);
                memcpy(name, base, keep);
                memcpy(name + keep, tail, (size_t)tl);
                if ((r = short_taken(dp, name)) < 0)
                        return -r;
                if (r == 0)
                        return 0;
        }
        return EEXIST;
}

/*
 * Room for n entries in a row in dp: their first offset. A directory in
 * clusters grows if it must, its new clusters zeroed; *tail says the
 * run ends in what was free to the end, so its next entry must be made
 * the end mark.
 */
static int
dir_room(struct dosnode *dp, uint32_t n, uint32_t *offp, int *tail)
{
        struct dosmount *dm = dp->d_mnt;
        struct dircur c = { dp, NULL, 0 };
        uint32_t off, run = 0, start = 0;
        int error, end = 0;

        for (off = 0;; off += DOS_DIRENT_SIZE) {
                const struct dos_dirent *de;

                if ((error = cur_entry(&c, off, &de)) != 0)
                        break;
                if (end || de->de_name[0] == DOS_DE_END) {
                        end = 1;
                } else if (de->de_name[0] != DOS_DE_FREE) {
                        run = 0;
                        continue;
                }
                if (run++ == 0)
                        start = off;
                if (run == n) {
                        cur_done(&c);
                        *offp = start;
                        *tail = end;
                        return 0;
                }
        }
        cur_done(&c);
        if (error != ENOENT)
                return error;
        /* off is the directory's end: grow it to hold the run. */
        if (dp->d_start == 0)
                return ENOSPC;          /* the fixed root is full */
        if (run == 0)
                start = off;
        if ((uint64_t)start + (uint64_t)n * DOS_DIRENT_SIZE > DOS_MAXDIRSIZE)
                return ENOSPC;
        if ((error = dosfs_extend(dp, (start + n * DOS_DIRENT_SIZE - 1) /
            dm->dm_csize, -1)) != 0)
                return error;
        {
                uint32_t ncl;

                if ((error = dosfs_chainlen(dm, dp->d_start, &ncl)) != 0)
                        return error;
                dp->d_size = (uint64_t)ncl * dm->dm_csize;
        }
        *offp = start;
        *tail = 1;
        return 0;
}

/*
 * Make entry nm in dp from de (its name made here); *offp is the short
 * entry's offset. The caller has checked nm, and that it is not there.
 */
int
dosfs_direnter(struct dosnode *dp, const char *nm, struct dos_dirent *de,
    uint32_t *offp)
{
        uint16_t *u = kmem_alloc(DOS_MAXNAMLEN * sizeof(uint16_t), KM_SLEEP);
        int nu = utf8_to_utf16(nm, u), tail, error;
        uint32_t nlfn = 0, off;
        size_t blen;
        uint8_t sum;

        if (nu <= 0) {
                error = EINVAL;
                goto out;
        }
        if (short_basis(nm, de->de_name, &de->de_ntres, &blen) != 0) {
                de->de_ntres = 0;
                if ((error = short_unique(dp, de->de_name, blen)) != 0)
                        goto out;
                nlfn = ((uint32_t)nu + LFN_CHARS - 1) / LFN_CHARS;
        }
        if ((error = dir_room(dp, nlfn + 1, &off, &tail)) != 0)
                goto out;
        sum = lfn_checksum(de->de_name);
        for (uint32_t i = 0; i < nlfn; i++) {
                /* Entry i holds part nlfn - i, the last part first. */
                uint32_t ord = nlfn - i;
                uint8_t e[DOS_DIRENT_SIZE];
                uint16_t part[LFN_CHARS];

                for (uint32_t k = 0; k < LFN_CHARS; k++) {
                        uint32_t idx = (ord - 1) * LFN_CHARS + k;

                        part[k] = idx < (uint32_t)nu ? u[idx] :
                            idx == (uint32_t)nu ? 0 : 0xffff;
                }
                memset(e, 0, sizeof(e));
                e[LFN_ORD] = (uint8_t)(ord | (i == 0 ? LFN_LAST : 0));
                e[LFN_ATTR] = DOS_ATTR_LFN;
                e[LFN_CHKSUM] = sum;
                for (int k = 0; k < 5; k++) {
                        e[LFN_NAME1 + 2 * k] = (uint8_t)part[k];
                        e[LFN_NAME1 + 2 * k + 1] = (uint8_t)(part[k] >> 8);
                }
                for (int k = 0; k < 6; k++) {
                        e[LFN_NAME2 + 2 * k] = (uint8_t)part[5 + k];
                        e[LFN_NAME2 + 2 * k + 1] = (uint8_t)(part[5 + k] >> 8);
                }
                for (int k = 0; k < 2; k++) {
                        e[LFN_NAME3 + 2 * k] = (uint8_t)part[11 + k];
                        e[LFN_NAME3 + 2 * k + 1] = (uint8_t)(part[11 + k] >>
                            8);
                }
                if ((error = dir_write(dp, off + i * DOS_DIRENT_SIZE,
                    (const struct dos_dirent *)(const void *)e, -1)) != 0)
                        goto out;
        }
        if ((error = dir_write(dp, off + nlfn * DOS_DIRENT_SIZE, de, -1)) != 0)
                goto out;
        /* What follows a run made in the free tail must read as the end. */
        if (tail) {
                error = dir_write(dp, off + (nlfn + 1) * DOS_DIRENT_SIZE, NULL,
                    DOS_DE_END);
                if (error == ENOENT)
                        error = 0;
        }
        *offp = off + nlfn * DOS_DIRENT_SIZE;
out:
        kmem_free(u, DOS_MAXNAMLEN * sizeof(uint16_t));
        return error;
}

/* Free entry f's entries in dp: its long name's and its short one. */
int
dosfs_dirremove(struct dosnode *dp, const struct dos_found *f)
{
        int error = 0;

        for (uint32_t off = f->fd_first; off <= f->fd_off && error == 0;
            off += DOS_DIRENT_SIZE)
                error = dir_write(dp, off, NULL, DOS_DE_FREE);
        return error;
}

/* 1 if dp has nothing but "." and "..", 0 if it has, or -error. */
int
dosfs_dirempty(struct dosnode *dp)
{
        struct dos_found *f = kmem_alloc(sizeof(*f), KM_SLEEP);
        uint32_t off = 0;
        int error, r = 1;

        while ((error = dosfs_dirnext(dp, &off, f)) == 0) {
                if (f->fd_de.de_name[0] == '.' &&
                    (strcmp(f->fd_name, ".") == 0 ||
                    strcmp(f->fd_name, "..") == 0))
                        continue;
                r = 0;
                break;
        }
        kmem_free(f, sizeof(*f));
        if (error != 0 && error != ENOENT)
                return -error;
        return r;
}

/*
 * A new directory's "." and ".." in its first cluster (zeroed), self
 * being its own cluster and parent its parent's (0 for the root).
 */
int
dosfs_dirinit(struct dosnode *dp, uint32_t self, uint32_t parent)
{
        struct dos_dirent de;
        int error;

        memset(&de, 0, sizeof(de));
        memset(de.de_name, ' ', 11);
        de.de_name[0] = '.';
        de.de_attr = DOS_ATTR_DIR;
        de.de_ctime = de.de_mtime = dp->d_mtime;
        de.de_cdate = de.de_mdate = de.de_adate = dp->d_mdate;
        dosfs_setcluster(&de, self);
        if ((error = dir_write(dp, 0, &de, -1)) != 0)
                return error;
        de.de_name[1] = '.';
        dosfs_setcluster(&de, parent);
        return dir_write(dp, DOS_DIRENT_SIZE, &de, -1);
}

/* The ".." entry of the directory at cluster dir, for reading or writing. */
static int
dotdot_buf(struct dosmount *dm, uint32_t dir, struct buf **bpp,
    struct dos_dirent **dep)
{
        struct dos_dirent *de;
        int error;

        if (dir < DOS_CLUST_FIRST || dir > dm->dm_maxclust)
                return EIO;
        if (DOS_DIRENT_SIZE * 2 > dm->dm_secsize)
                return EIO;
        if ((error = dosfs_bread(dm, (uint32_t)dosfs_clsec(dm, dir),
            bpp)) != 0)
                return error;
        de = (struct dos_dirent *)(void *)((char *)(*bpp)->b_data +
            DOS_DIRENT_SIZE);
        if (memcmp(de->de_name, "..         ", 11) != 0 ||
            (de->de_attr & DOS_ATTR_DIR) == 0) {
                brelse(*bpp);
                return EIO;
        }
        *dep = de;
        return 0;
}

/* The parent of the directory at cluster dir: its cluster (0: root). */
int
dosfs_dotdot(struct dosmount *dm, uint32_t dir, uint32_t *parent)
{
        struct dos_dirent *de;
        struct buf *bp;
        int error;

        if ((error = dotdot_buf(dm, dir, &bp, &de)) != 0)
                return error;
        *parent = dosfs_cluster(de);
        if (dm->dm_fattype == 32 && *parent == dm->dm_rootclust)
                *parent = 0;
        brelse(bp);
        return 0;
}

/* The directory at cluster dir moved under the one at parent (0: root). */
int
dosfs_setdotdot(struct dosmount *dm, uint32_t dir, uint32_t parent)
{
        struct dos_dirent *de;
        struct buf *bp;
        int error;

        if ((error = dotdot_buf(dm, dir, &bp, &de)) != 0)
                return error;
        if (dm->dm_fattype == 32 && parent == dm->dm_rootclust)
                parent = 0;
        dosfs_setcluster(de, parent);
        bdwrite(bp);
        return 0;
}

/* One entry into uio; 1 if it does not fit. */
static int
put_dirent(struct uio *uio, uint64_t ino, off_t next, const char *nm,
    size_t len, int *error)
{
        size_t reclen = DIRENT_RECLEN(len);
        char *rec;
        struct dirent *d;

        if ((ssize_t)reclen > uio->uio_resid)
                return 1;
        rec = kmem_zalloc(reclen, KM_SLEEP);
        d = (struct dirent *)(void *)rec;
        d->d_ino = ino;
        d->d_off = next;
        d->d_reclen = (uint16_t)reclen;
        memcpy(d->d_name, nm, len);
        *error = uiomove(rec, reclen, UIO_READ, uio);
        kmem_free(rec, reclen);
        return 0;
}

/*
 * Entries of dp into uio as dirents. The offset is the byte offset of
 * the next entry; the root, which has no "." or ".." on disk, has them
 * made at offsets 0 and 32, and its entries 64 bytes along.
 */
int
dosfs_readdir_uio(struct dosnode *dp, struct uio *uio, int *eofp)
{
        struct dosmount *dm = dp->d_mnt;
        int isroot = (DTOV(dp)->v_flag & VROOT) != 0;
        uint32_t bias = isroot ? 2 * DOS_DIRENT_SIZE : 0;
        struct dos_found *f;
        uint32_t off;
        int error = 0;

        *eofp = 0;
        if (uio->uio_offset < 0 || uio->uio_offset >= (off_t)DOS_MAXDIRSIZE +
            (off_t)bias) {
                *eofp = 1;
                return 0;
        }
        off = (uint32_t)uio->uio_offset;
        while (isroot && off < bias) {
                const char *nm = off == 0 ? "." : "..";

                if (put_dirent(uio, DOS_ROOTID, (off_t)off + DOS_DIRENT_SIZE,
                    nm, strlen(nm), &error))
                        return 0;
                if (error != 0)
                        return error;
                off += DOS_DIRENT_SIZE;
                uio->uio_offset = (off_t)off;
        }
        off = (off - bias) & ~(uint32_t)(DOS_DIRENT_SIZE - 1);
        f = kmem_alloc(sizeof(*f), KM_SLEEP);
        for (;;) {
                uint32_t next = off;

                if ((error = dosfs_dirnext(dp, &next, f)) != 0) {
                        if (error == ENOENT) {
                                error = 0;
                                *eofp = 1;
                        }
                        break;
                }
                if (put_dirent(uio, dosfs_nodeid(dm, dp, f),
                    (off_t)(next + bias), f->fd_name, f->fd_namelen, &error))
                        break;
                if (error != 0)
                        break;
                off = next;
                uio->uio_offset = (off_t)(off + bias);
        }
        kmem_free(f, sizeof(*f));
        return error;
}
