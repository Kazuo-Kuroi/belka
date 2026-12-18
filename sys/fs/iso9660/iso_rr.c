/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/* System Use Sharing Protocol and Rock Ridge directory extensions. */

#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/stat.h>
#include <sys/systm.h>

#include "fs/iso9660/iso9660.h"

#define SUSP_MAX_CE     16
#define SUSP_MAX_BYTES  65536
#define RR_CONTINUE     1
#define RR_CURRENT      2
#define RR_PARENT       4
#define RR_ROOT         8

static int
rr_component_valid(const uint8_t *p, size_t len)
{
        for (size_t i = 0; i < len; i++)
                if (p[i] == '/' || p[i] == 0)
                        return 0;
        return len != 0;
}

static int
rr_attributes(const uint8_t *p, size_t len, struct iso_rr *rr)
{
        struct iso_entry *ent = rr->rr_entry;
        uint32_t mode, links, uid, gid;

        if ((len != 36 && len != 44) || rr->rr_posix ||
            iso_dual32(p + 4, &mode) != 0 ||
            iso_dual32(p + 12, &links) != 0 || links == 0 ||
            iso_dual32(p + 20, &uid) != 0 ||
            iso_dual32(p + 28, &gid) != 0 ||
            (len == 44 && iso_dual32(p + 36, &rr->rr_serial) != 0))
                return EIO;

        rr->rr_posix = 1;
        ent->ie_mode = mode & 01777;     /* no set-ID execution from media */
        ent->ie_nlink = links;
        ent->ie_uid = uid;
        ent->ie_gid = gid;
        switch (mode & S_IFMT) {
        case S_IFDIR:
                ent->ie_type = VDIR;
                break;
        case S_IFREG:
                ent->ie_type = VREG;
                break;
        case S_IFLNK:
                ent->ie_type = VLNK;
                break;
        default:
                ent->ie_type = VNON;
                ent->ie_record.ir_unsupported = 1;
                break;
        }
        return 0;
}

static int
rr_name(const uint8_t *p, size_t len, struct iso_rr *rr)
{
        struct iso_entry *ent = rr->rr_entry;
        unsigned int flags = p[4];
        const uint8_t *name = p + 5;
        size_t n = len - 5;

        if (rr->rr_nm && !rr->rr_nm_more)
                return EIO;
        switch (flags) {
        case 0:
        case RR_CONTINUE:
                if (!rr_component_valid(name, n))
                        return EIO;
                break;
        case RR_CURRENT:
        case RR_PARENT:
                if (n != 0 || rr->rr_nm ||
                    strcmp(ent->ie_name, flags == RR_CURRENT ? "." : "..") != 0)
                        return EIO;
                return 0;
        default:
                return EOPNOTSUPP;
        }
        if (n > ISO_NAMEMAX - rr->rr_namelen)
                return ENAMETOOLONG;
        memcpy(ent->ie_name + rr->rr_namelen, name, n);
        rr->rr_namelen += n;
        ent->ie_name[rr->rr_namelen] = '\0';
        rr->rr_nm = 1;
        rr->rr_nm_more = (flags & RR_CONTINUE) != 0;
        return 0;
}

static int
rr_link(const uint8_t *p, size_t len, struct iso_rr *rr)
{
        struct iso_entry *ent = rr->rr_entry;
        char *link = ent->ie_link;

        if (len < 7 || (p[4] & ~RR_CONTINUE) != 0 ||
            (rr->rr_sl && !rr->rr_sl_more))
                return EIO;
        rr->rr_sl = 1;
        rr->rr_sl_more = (p[4] & RR_CONTINUE) != 0;
        for (size_t off = 5; off < len;) {
                size_t n, sep;
                unsigned int flags;
                const uint8_t *part;

                if (len - off < 2)
                        return EIO;
                flags = p[off];
                n = p[off + 1];
                off += 2;
                if (n > len - off)
                        return EIO;
                part = p + off;
                off += n;

                sep = rr->rr_linklen != 0 && !rr->rr_component_more &&
                    link[rr->rr_linklen - 1] != '/';
                switch (flags) {
                case 0:
                case RR_CONTINUE:
                        if (!rr_component_valid(part, n))
                                return EIO;
                        break;
                case RR_CURRENT:
                case RR_PARENT:
                case RR_ROOT:
                        if (n != 0 || rr->rr_component_more ||
                            (flags == RR_ROOT && rr->rr_linklen != 0))
                                return EIO;
                        part = (const uint8_t *)(flags == RR_ROOT ? "/" :
                            flags == RR_CURRENT ? "." : "..");
                        n = flags == RR_PARENT ? 2 : 1;
                        break;
                default:
                        return EOPNOTSUPP;
                }
                if (sep + n >= MAXPATHLEN - rr->rr_linklen)
                        return ENAMETOOLONG;
                if (sep)
                        link[rr->rr_linklen++] = '/';
                memcpy(link + rr->rr_linklen, part, n);
                rr->rr_linklen += n;
                link[rr->rr_linklen] = '\0';
                rr->rr_component_more = (flags & RR_CONTINUE) != 0;
        }
        return 0;
}

static int
rr_times(const uint8_t *p, size_t len, struct iso_entry *ent)
{
        unsigned int flags = p[4];
        size_t width = (flags & 0x80) != 0 ? 17 : 7;
        size_t off = 5;

        for (unsigned int bit = 1; bit < 0x80; bit <<= 1) {
                struct timespec time;
                int error;

                if ((flags & bit) == 0)
                        continue;
                if (width > len - off)
                        return EIO;
                error = iso_date(p + off, width == 17, &time);
                if (error != 0)
                        return error;
                if (bit == 2)
                        ent->ie_mtime = time;
                else if (bit == 4)
                        ent->ie_atime = time;
                else if (bit == 8)
                        ent->ie_ctime = time;
                off += width;
        }
        return len == off ? 0 : EIO;
}

static int
rr_extension(const uint8_t *p, size_t len, struct iso_rr *rr)
{
        size_t id;

        if (len < 8 || 8u + p[4] + p[5] + p[6] != len)
                return EIO;
        id = p[4];
        if ((id == 10 && memcmp(p + 8, "RRIP_1991A", id) == 0) ||
            (id == 10 && memcmp(p + 8, "IEEE_P1282", id) == 0) ||
            (id == 9 && memcmp(p + 8, "IEEE_1282", id) == 0))
                rr->rr_er = 1;
        return 0;
}

static int
rr_field(const uint8_t *p, size_t len, unsigned int sig, struct iso_rr *rr)
{
        struct iso_entry *ent = rr->rr_entry;

        if (sig == ('E' << 8 | 'R'))
                return rr_extension(p, len, rr);
        if (ent == NULL)
                return 0;       /* looking for ER in the root */
        switch (sig) {
        case 'P' << 8 | 'X':
                return rr_attributes(p, len, rr);
        case 'N' << 8 | 'M':
                if (!rr->rr_names)
                        break;
                return len >= 5 ? rr_name(p, len, rr) : EIO;
        case 'S' << 8 | 'L':
                return rr_link(p, len, rr);
        case 'T' << 8 | 'F':
                return len >= 5 ? rr_times(p, len, ent) : EIO;
        case 'C' << 8 | 'L':
                if (len != 12 || rr->rr_child != 0 ||
                    iso_dual32(p + 4, &rr->rr_child) != 0 || rr->rr_child == 0)
                        return EIO;
                break;
        case 'P' << 8 | 'L':
                if (len != 12 || rr->rr_parent != 0 ||
                    iso_dual32(p + 4, &rr->rr_parent) != 0 || rr->rr_parent == 0)
                        return EIO;
                break;
        case 'R' << 8 | 'E':
                if (len != 4)
                        return EIO;
                rr->rr_hidden = 1;
                break;
        case 'S' << 8 | 'F':
        case 'Z' << 8 | 'F':     /* zisofs compressed data */
                rr->rr_sparse = 1;
                break;
        }
        return 0;
}

/* Bound continuation count and total bytes, even for an on-disk CE loop. */
int
iso_rr_read(const struct iso_mount *im, const uint8_t *data, size_t len,
    struct iso_rr *rr)
{
        uint8_t *cont = NULL;
        size_t allocated = 0, bytes = 0;
        unsigned int hops = 0;
        int error = 0;

        for (;;) {
                uint32_t block = 0, offset = 0, next = 0;

                while (len >= 4 && data[0] != 0) {
                        unsigned int sig = (unsigned int)data[0] << 8 | data[1];
                        size_t n = data[2];

                        if (n < 4 || n > len) {
                                error = EIO;
                                goto out;
                        }
                        if (data[3] == 1) {
                                if (sig == ('S' << 8 | 'T'))
                                        break;
                                if (sig == ('C' << 8 | 'E')) {
                                        if (n != 28 || next != 0 ||
                                            iso_dual32(data + 4, &block) != 0 ||
                                            iso_dual32(data + 12, &offset) != 0 ||
                                            iso_dual32(data + 20, &next) != 0 ||
                                            offset >= im->im_block || next == 0) {
                                                error = EIO;
                                                goto out;
                                        }
                                } else if ((error = rr_field(data, n, sig, rr))
                                    != 0) {
                                        goto out;
                                }
                        }
                        data += n;
                        len -= n;
                }
                if (next == 0)
                        break;
                if (++hops > SUSP_MAX_CE || next > SUSP_MAX_BYTES - bytes) {
                        error = EIO;
                        goto out;
                }
                bytes += next;
                if (cont != NULL)
                        kmem_free(cont, allocated);
                allocated = next;
                cont = kmem_alloc(allocated, KM_SLEEP);
                error = iso_read(im, (uint64_t)block * im->im_block + offset,
                    cont, allocated);
                if (error != 0)
                        goto out;
                data = cont;
                len = allocated;
        }

        if (rr->rr_nm_more || rr->rr_sl_more || rr->rr_component_more ||
            (rr->rr_nm && (strcmp(rr->rr_entry->ie_name, ".") == 0 ||
            strcmp(rr->rr_entry->ie_name, "..") == 0))) {
                error = EIO;
                goto out;
        }
        if (rr->rr_entry != NULL) {
                if (rr->rr_sl && !rr->rr_posix)
                        rr->rr_entry->ie_type = VLNK;
                if (rr->rr_sl != (rr->rr_entry->ie_type == VLNK))
                        error = EIO;
        }
out:
        if (cont != NULL)
                kmem_free(cont, allocated);
        return error;
}
