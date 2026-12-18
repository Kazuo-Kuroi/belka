/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/* ISO 9660 primary volumes and directory records. */

#include <sys/blkdev.h>
#include <sys/buf.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/stat.h>
#include <sys/systm.h>

#include "fs/iso9660/iso9660.h"

#define ISO_PVD_FIRST   16
#define ISO_VD_PRIMARY  1
#define ISO_VD_END      255
#define ISO_VD_LIMIT    256
#define ISO_REC_FIXED   33
#define ISO_DIR_ID      (UINT64_C(1) << 63)
#define ISO_PX_ID       (UINT64_C(1) << 62)

static int
iso_dual16(const uint8_t *p, uint32_t *v)
{
        uint32_t le = p[0] | (uint32_t)p[1] << 8;

        if (le != ((uint32_t)p[2] << 8 | p[3]))
                return EIO;
        *v = le;
        return 0;
}

int
iso_dual32(const uint8_t *p, uint32_t *v)
{
        uint32_t le = p[0] | (uint32_t)p[1] << 8 |
            (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;

        if (le != ((uint32_t)p[4] << 24 | (uint32_t)p[5] << 16 |
            (uint32_t)p[6] << 8 | p[7]))
                return EIO;
        *v = le;
        return 0;
}

int
iso_read(const struct iso_mount *im, uint64_t offset, void *buf, size_t len)
{
        uint8_t *dst = buf;
        uint32_t io = im->im_io;

        if (offset > im->im_size || len > im->im_size - offset)
                return EIO;
        while (len != 0) {
                size_t off = (size_t)(offset % io);
                uint64_t sector = (offset - off) / im->im_dev->bd_secsize;
                uint64_t left = (im->im_dev->bd_nsectors - sector) *
                    im->im_dev->bd_secsize;
                size_t count = left < io ? (size_t)left : io;
                size_t n = io - off;
                struct buf *bp;
                int error;

                if (n > len)
                        n = len;
                error = bread(im->im_dev, sector, count, &bp);
                if (error != 0)
                        return error;
                memcpy(dst, (const uint8_t *)bp->b_data + off, n);
                brelse(bp);
                dst += n;
                offset += n;
                len -= n;
        }
        return 0;
}

static int
iso_leap(int year)
{
        return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

int
iso_date(const uint8_t *p, int longform, struct timespec *ts)
{
        static const unsigned int days[] =
            { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
        int parts[7], year, month, zone;
        int64_t y, d;

        if (longform) {
                for (int i = 0, off = 0; i < 7; i++) {
                        int n = i == 0 ? 4 : 2;

                        parts[i] = 0;
                        for (int j = 0; j < n; j++, off++) {
                                if (p[off] < '0' || p[off] > '9')
                                        return EIO;
                                parts[i] = 10 * parts[i] + p[off] - '0';
                        }
                }
                zone = (int8_t)p[16];
        } else {
                parts[0] = 1900 + p[0];
                for (int i = 1; i < 6; i++)
                        parts[i] = p[i];
                parts[6] = 0;
                zone = (int8_t)p[6];
        }

        year = parts[0];
        month = parts[1];
        if (year == 0 || month < 1 || month > 12 || parts[2] < 1 ||
            (unsigned int)parts[2] > days[month - 1] +
            (month == 2 && iso_leap(year)) || parts[3] > 23 ||
            parts[4] > 59 || parts[5] > 59 || zone < -48 || zone > 52)
                return EIO;
        y = year - 1;
        d = 365 * (y - 1969) + y / 4 - 1969 / 4 -
            (y / 100 - 1969 / 100) + y / 400 - 1969 / 400;
        for (int i = 1; i < month; i++)
                d += days[i - 1] + (i == 2 && iso_leap(year));
        ts->tv_sec = (d + parts[2] - 1) * 86400 + parts[3] * 3600 +
            parts[4] * 60 + parts[5] - zone * 900;
        ts->tv_nsec = parts[6] * 10000000;
        return 0;
}

static int
iso_decode(const struct iso_mount *im, const uint8_t *p, size_t len,
    struct iso_record *rec, size_t *su)
{
        uint32_t lba, size, sequence;

        if (len < ISO_REC_FIXED || p[0] > len || p[32] == 0 ||
            (size_t)(ISO_REC_FIXED + p[32] + (p[32] % 2 == 0)) > p[0] ||
            iso_dual32(p + 2, &lba) != 0 || iso_dual32(p + 10, &size) != 0 ||
            iso_dual16(p + 28, &sequence) != 0)
                return EIO;

        rec->ir_offset = ((uint64_t)lba + p[1]) * im->im_block;
        rec->ir_size = size;
        rec->ir_flags = p[25];
        rec->ir_unsupported = sequence != 1 || p[26] != 0 || p[27] != 0;
        if (rec->ir_offset > im->im_size ||
            (!rec->ir_unsupported && size > im->im_size - rec->ir_offset))
                return EIO;
        rec->ir_time = (struct timespec){ 0, 0 };
        (void)iso_date(p + 18, 0, &rec->ir_time);
        *su = ISO_REC_FIXED + p[32] + (p[32] % 2 == 0);
        return 0;
}

static int
iso_rawrecord(const struct iso_mount *im, uint64_t pos, uint64_t end,
    uint8_t *p)
{
        int error;

        if ((error = iso_read(im, pos, p, 1)) != 0 || p[0] == 0)
                return error;
        if (p[0] > end - pos || p[0] > ISO_SECTOR - pos % ISO_SECTOR)
                return EIO;
        return iso_read(im, pos, p, p[0]);
}

static uint64_t
iso_blocks(const struct iso_mount *im, uint32_t len)
{
        return ((uint64_t)len + im->im_block - 1) / im->im_block *
            (im->im_block / 512);
}

static void
iso_attr(const struct iso_mount *im, struct iso_entry *ent)
{
        const struct iso_record *rec = &ent->ie_record;

        ent->ie_type = (rec->ir_flags & ISO_DIR) != 0 ? VDIR : VREG;
        ent->ie_mode = ent->ie_type == VDIR ? 0555 : 0444;
        ent->ie_uid = ent->ie_gid = 0;
        ent->ie_nlink = ent->ie_type == VDIR ? 2 : 1;
        ent->ie_atime = ent->ie_mtime = ent->ie_ctime = rec->ir_time;
        ent->ie_link[0] = '\0';
        ent->ie_size = rec->ir_size;
        ent->ie_blocks = iso_blocks(im, rec->ir_size);
        ent->ie_sections = 1;
}

static int
iso_system_use(const struct iso_mount *im, const uint8_t *p, size_t su,
    struct iso_rr *rr)
{
        if (!im->im_susp || su + im->im_skip >= p[0])
                return 0;
        su += im->im_skip;
        return iso_rr_read(im, p + su, p[0] - su, rr);
}

static int
iso_directory(const struct iso_mount *im, uint64_t pos, struct iso_entry *ent)
{
        uint8_t p[255];
        struct iso_rr rr = { .rr_entry = ent };
        size_t su;
        int error;

        if (pos >= im->im_size)
                return EIO;
        if ((error = iso_rawrecord(im, pos, im->im_size, p)) != 0)
                return error;
        if (iso_decode(im, p, p[0], &ent->ie_record, &su) != 0 ||
            p[32] != 1 || p[33] != 0 ||
            ent->ie_record.ir_offset != pos ||
            (ent->ie_record.ir_flags & (ISO_DIR | ISO_MULTI)) != ISO_DIR ||
            ent->ie_record.ir_size < p[0] || ent->ie_record.ir_unsupported)
                return EIO;
        iso_attr(im, ent);
        error = iso_system_use(im, p, su, &rr);
        if (error != 0 || ent->ie_type != VDIR)
                return error != 0 ? error : EIO;
        ent->ie_id = ISO_DIR_ID | pos;
        return 0;
}

/* Plain ISO names use the primary hierarchy and omit the version suffix. */
static int
iso_name(const uint8_t *p, char *name)
{
        const uint8_t *id = p + ISO_REC_FIXED;
        size_t len = p[32];

        if (len == 1 && id[0] <= 1) {
                memcpy(name, id[0] == 0 ? ".\0" : "..", 3);
                return 0;
        }
        if ((p[25] & ISO_DIR) == 0) {
                size_t version = len;

                while (version != 0 && id[version - 1] >= '0' &&
                    id[version - 1] <= '9')
                        version--;
                if (version != len && version != 0 && id[version - 1] == ';')
                        len = version - 1;
                if (len != 0 && id[len - 1] == '.')
                        len--;
        }
        for (size_t i = 0; i < len; i++) {
                unsigned int c = id[i];

                if (c == 0 || c == '/')
                        return EIO;
                name[i] = (char)(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
        }
        name[len] = '\0';
        return len == 0 || strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ?
            EIO : 0;
}

static int
iso_nextrecord(const struct iso_mount *im, const struct iso_record *dir,
    uint64_t *off, uint8_t *p)
{
        while (*off < dir->ir_size) {
                uint64_t pos = dir->ir_offset + *off;
                int error = iso_rawrecord(im, pos, dir->ir_offset +
                    dir->ir_size, p);

                if (error != 0)
                        return error;
                if (p[0] != 0) {
                        *off += p[0];
                        return 0;
                }
                *off += ISO_SECTOR - pos % ISO_SECTOR;
        }
        return ENOENT;
}

/*
 * File sections are consecutive directory records, with possible sector
 * padding between them. Measure the file on the first pass and build its
 * extent map on lookup. Rock Ridge metadata comes from the first record.
 */
static int
iso_sections(const struct iso_mount *im, const struct iso_record *dir,
    uint64_t *off, const uint8_t *first, struct iso_entry *ent,
    struct iso_extent *map)
{
        struct iso_record rec = ent->ie_record;
        size_t capacity = ent->ie_sections;
        uint64_t size = 0, blocks = 0;
        size_t count = 0;
        int unsupported = 0;

        if ((rec.ir_flags & ISO_DIR) != 0)
                return EIO;
        for (;;) {
                uint8_t p[255];
                size_t su;
                int error;

                if (rec.ir_size > INT64_MAX - size)
                        return EOVERFLOW;
                if (map != NULL) {
                        if (count == capacity)
                                return EIO;
                        map[count] = (struct iso_extent){ size, rec.ir_offset };
                }
                count++;
                size += rec.ir_size;
                blocks += iso_blocks(im, rec.ir_size);
                unsupported |= rec.ir_unsupported;
                if ((rec.ir_flags & ISO_MULTI) == 0)
                        break;
                error = iso_nextrecord(im, dir, off, p);
                if (error != 0)
                        return error == ENOENT ? EIO : error;
                if (iso_decode(im, p, p[0], &rec, &su) != 0 ||
                    p[32] != first[32] ||
                    ((p[25] ^ first[25]) & ~(ISO_MULTI | 0x10)) != 0 ||
                    memcmp(first + ISO_REC_FIXED, p + ISO_REC_FIXED,
                    p[32]) != 0)
                        return EIO;
        }
        if (map != NULL && (count != capacity || size != ent->ie_size ||
            blocks != ent->ie_blocks || unsupported))
                return EIO;
        ent->ie_size = size;
        ent->ie_blocks = blocks;
        ent->ie_sections = count;
        ent->ie_record.ir_unsupported |= unsupported;
        return 0;
}

int
iso_load_extents(const struct iso_mount *im, const struct iso_record *dir,
    struct iso_entry *ent, struct iso_extent **mapp)
{
        uint64_t off = ent->ie_diroff;
        uint8_t first[255];
        size_t bytes = ent->ie_sections * sizeof(**mapp);
        struct iso_extent *map;
        int error;

        *mapp = NULL;
        if (ent->ie_sections == 1 || ent->ie_record.ir_unsupported)
                return 0;
        error = iso_nextrecord(im, dir, &off, first);
        if (error != 0)
                return error == ENOENT ? EIO : error;
        map = kmem_alloc(bytes, KM_NOSLEEP);
        if (map == NULL)
                return ENOMEM;
        error = iso_sections(im, dir, &off, first, ent, map);
        if (error != 0) {
                kmem_free(map, bytes);
                return error;
        }
        *mapp = map;
        return 0;
}

int
iso_dirnext(const struct iso_mount *im, const struct iso_record *dir,
    uint64_t *off, struct iso_entry *ent)
{
        uint8_t p[255];

        for (;;) {
                uint64_t pos;
                struct iso_rr rr = { .rr_entry = ent };
                int error = iso_nextrecord(im, dir, off, p);
                size_t su;

                if (error != 0)
                        return error;
                ent->ie_diroff = *off - p[0];
                pos = dir->ir_offset + ent->ie_diroff;
                if ((error = iso_decode(im, p, p[0], &ent->ie_record,
                    &su)) != 0 || (error = iso_name(p, ent->ie_name)) != 0)
                        return error;
                iso_attr(im, ent);
                if ((p[25] & ISO_MULTI) != 0 && (error = iso_sections(im,
                    dir, off, p, ent, NULL)) != 0)
                        return error;
                rr.rr_names = p[32] != 1 || p[33] > 1;
                if ((error = iso_system_use(im, p, su, &rr)) != 0)
                        return error;
                if (ent->ie_sections > 1 && (ent->ie_type == VDIR ||
                    ent->ie_type == VLNK || rr.rr_child != 0 ||
                    rr.rr_parent != 0))
                        return EIO;
                if (rr.rr_hidden || (ent->ie_record.ir_flags & 0x04) != 0)
                        continue;       /* relocated or associated entry */
                if ((ent->ie_type == VDIR) !=
                    ((ent->ie_record.ir_flags & ISO_DIR) != 0) &&
                    rr.rr_child == 0)
                        return EIO;
                if (rr.rr_child != 0 || rr.rr_parent != 0) {
                        uint32_t lba = rr.rr_child;

                        if (rr.rr_parent != 0) {
                                if (p[32] != 1 || p[33] != 1 || lba != 0)
                                        return EIO;
                                lba = rr.rr_parent;
                        } else if (p[32] == 1 && p[33] <= 1) {
                                return EIO;
                        }
                        if (rr.rr_child != 0 &&
                            (uint64_t)lba * im->im_block == dir->ir_offset)
                                return EIO;
                        return iso_directory(im, (uint64_t)lba * im->im_block,
                            ent);
                }
                if (rr.rr_sparse)
                        ent->ie_record.ir_unsupported = 1;
                if (ent->ie_type == VDIR)
                        ent->ie_id = ISO_DIR_ID | ent->ie_record.ir_offset;
                else if (rr.rr_serial != 0)
                        ent->ie_id = ISO_PX_ID | rr.rr_serial;
                else
                        ent->ie_id = pos;
                return 0;
        }
}

int
iso_probe(struct iso_mount *im, struct iso_entry *root)
{
        uint8_t *vd = kmem_alloc(ISO_SECTOR, KM_SLEEP);
        uint8_t p[255];
        uint32_t blocks, block, set, seq;
        uint64_t rootpos = 0, size = 0;
        size_t su;
        unsigned int i;
        int error = EINVAL, found = 0;

        for (i = ISO_PVD_FIRST; i < ISO_VD_LIMIT; i++) {
                error = iso_read(im, (uint64_t)i * ISO_SECTOR, vd, ISO_SECTOR);
                if (error != 0)
                        goto out;
                error = EINVAL;
                if (memcmp(vd + 1, "CD001", 5) != 0)
                        goto out;
                if (vd[0] == ISO_VD_END)
                        break;
                if (vd[0] != ISO_VD_PRIMARY || found)
                        continue;
                if (vd[6] != 1 || iso_dual32(vd + 80, &blocks) != 0 ||
                    iso_dual16(vd + 120, &set) != 0 ||
                    iso_dual16(vd + 124, &seq) != 0 ||
                    iso_dual16(vd + 128, &block) != 0 ||
                    (block != 512 && block != 1024 && block != ISO_SECTOR) ||
                    (size = (uint64_t)blocks * block) > im->im_size ||
                    size < (uint64_t)(i + 1) * ISO_SECTOR)
                        goto out;
                if (set != 1 || seq != 1) {
                        error = EOPNOTSUPP;
                        goto out;
                }
                im->im_block = block;
                if (iso_decode(im, vd + 156, 34, &root->ie_record, &su) != 0 ||
                    vd[188] != 1 || vd[189] != 0 ||
                    (root->ie_record.ir_flags & (ISO_DIR | ISO_MULTI)) !=
                    ISO_DIR ||
                    root->ie_record.ir_unsupported ||
                    root->ie_record.ir_offset > size ||
                    root->ie_record.ir_size > size - root->ie_record.ir_offset)
                        goto out;
                rootpos = root->ie_record.ir_offset;
                found = 1;
        }
        if (!found || i == ISO_VD_LIMIT || vd[0] != ISO_VD_END ||
            vd[6] != 1 || (uint64_t)(i + 1) * ISO_SECTOR > size)
                goto out;

        im->im_size = size;
        error = EIO;
        if (rootpos >= size ||
            (error = iso_rawrecord(im, rootpos, size, p)) != 0)
                goto out;
        error = iso_decode(im, p, p[0], &root->ie_record, &su);
        if (error != 0)
                goto out;
        /* SUSP's SP can start after the CD-ROM XA prefix in the root. */
        for (unsigned int skip = 0; skip <= 14; skip += 14) {
                size_t off = su + skip;
                struct iso_rr rr = { 0 };

                if (off + 7 > p[0] || memcmp(p + off, "SP\7\1\xbe\xef", 6))
                        continue;
                error = iso_rr_read(im, p + off, p[0] - off, &rr);
                if (error != 0)
                        goto out;
                if (rr.rr_er) {
                        im->im_susp = 1;
                        im->im_skip = p[off + 6];
                }
                break;
        }
        error = iso_directory(im, rootpos, root);
out:
        kmem_free(vd, ISO_SECTOR);
        return error;
}
