/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * dosfs: little-endian fields, cluster numbers in entries, and FAT's
 * dates and times (local time on DOS; Belka keeps UTC in them).
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/compiler.h>
#include <sys/time.h>

#include "fs/dosfs/dosfs.h"

CTASSERT(sizeof(struct dos_dirent) == DOS_DIRENT_SIZE);
CTASSERT(offsetof(struct dos_dirent, de_cluslo) == 26);
CTASSERT(offsetof(struct dos_dirent, de_size) == 28);

uint16_t
dosfs_le16(const uint8_t *p)
{
        return (uint16_t)(p[0] | p[1] << 8);
}

uint32_t
dosfs_le32(const uint8_t *p)
{
        return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
            (uint32_t)p[3] << 24;
}

void
dosfs_setle32(uint8_t *p, uint32_t v)
{
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
        p[2] = (uint8_t)(v >> 16);
        p[3] = (uint8_t)(v >> 24);
}

/* An entry's first cluster (the high half is FAT32's; zero elsewhere). */
uint32_t
dosfs_cluster(const struct dos_dirent *de)
{
        return (uint32_t)de->de_clushi << 16 | de->de_cluslo;
}

void
dosfs_setcluster(struct dos_dirent *de, uint32_t cl)
{
        de->de_clushi = (uint16_t)(cl >> 16);
        de->de_cluslo = (uint16_t)cl;
}

/* Days since 1970-01-01 of a date in the proleptic Gregorian calendar. */
static int64_t
days_from_civil(int64_t y, unsigned int m, unsigned int d)
{
        int64_t era;
        unsigned int yoe, doy, doe;

        y -= m <= 2;
        era = (y >= 0 ? y : y - 399) / 400;
        yoe = (unsigned int)(y - era * 400);
        doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
        doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
        return era * 146097 + (int64_t)doe - 719468;
}

/* A FAT date and time for t, seconds since the epoch: 1980 to 2107. */
void
dosfs_settime(uint64_t t, uint16_t *date, uint16_t *time)
{
        int64_t days = (int64_t)(t / 86400), era, y;
        unsigned int secs = (unsigned int)(t % 86400), doe, yoe, doy, mp;
        unsigned int m, d;

        days += 719468;
        era = (days >= 0 ? days : days - 146096) / 146097;
        doe = (unsigned int)(days - era * 146097);
        yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
        y = (int64_t)yoe + era * 400;
        doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
        mp = (5 * doy + 2) / 153;
        d = doy - (153 * mp + 2) / 5 + 1;
        m = mp < 10 ? mp + 3 : mp - 9;
        y += m <= 2;
        if (y < 1980) {
                *date = 1 << 5 | 1;             /* 1980-01-01 00:00:00 */
                *time = 0;
                return;
        }
        if (y > 2107) {
                *date = (uint16_t)(127 << 9 | 12 << 5 | 31);
                *time = (uint16_t)(23 << 11 | 59 << 5 | 29);
                return;
        }
        *date = (uint16_t)((y - 1980) << 9 | m << 5 | d);
        *time = (uint16_t)((secs / 3600) << 11 | (secs / 60 % 60) << 5 |
            (secs % 60) / 2);
}

/* Seconds since the epoch of a FAT date and time; 0 for no date. */
uint64_t
dosfs_gettime(uint16_t date, uint16_t time)
{
        unsigned int m = (date >> 5) & 15, d = date & 31;
        int64_t days;

        if (date == 0 || m < 1 || m > 12 || d < 1)
                return 0;
        days = days_from_civil(1980 + (date >> 9), m, d);
        return (uint64_t)days * 86400 + (uint64_t)(time >> 11) * 3600 +
            (uint64_t)((time >> 5) & 63) * 60 + (uint64_t)(time & 31) * 2;
}

uint64_t
dosfs_now(void)
{
        struct timespec ts;

        gethrestime(&ts);
        return ts.tv_sec < 0 ? 0 : (uint64_t)ts.tv_sec;
}
