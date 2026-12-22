/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-21
 * SPDX-License-Identifier: MIT
 */

/*
 * A plan: a change to the system, written down before it is made. It is
 * the file "plan" of a directory, STAGING or PREVIOUS, whose "files"
 * holds the new files under their own paths. Its text:
 *
 *   belka-plan 1
 *   kind install | delete | upgrade | back
 *   now NAME SHA256 | -         a fileset's manifest before the change
 *   set NAME SHA256 | -         and after it; "-" for not installed
 *
 * then what to do, in order:
 *
 *   m MODE UID GID PATH         make the directory, or set its mode
 *   p PATH                      put the new file in place
 *   q SHA256 | - PATH           the same if what is there still has that
 *                               hash, or "-", nothing is; else put it
 *                               beside, as PATH.new
 *   x PATH                      remove it
 *   y SHA256 PATH               the same if it still has that hash
 *   r PATH                      remove the directory, if it is empty
 *
 * q and y are for configuration, which may change between a plan's
 * making and its use.
 */

#ifndef _PLAN_H_
#define _PLAN_H_

#include "sysinstall.h"

struct op {
        char            type;
        mode_t          mode;
        uid_t           uid;
        gid_t           gid;
        int             nohash;         /* "-" */
        uint8_t         hash[HASH_LEN];
        const char      *path;
};

struct plan {
        char            kind[16];
        char            now[MAX_SETS][NAME_LEN + HASH_HEX];
        char            set[MAX_SETS][NAME_LEN + HASH_HEX];
        int             nnow, nset;
        struct op       *ops;
        size_t          nops, room;
};

void plan_add(struct plan *, char, const char *);
struct op *plan_last(struct plan *);
void plan_set(struct plan *, int, const char *, const uint8_t *);
void plan_write(const struct plan *, const char *);
struct plan *plan_read(const char *);

#endif /* _PLAN_H_ */
