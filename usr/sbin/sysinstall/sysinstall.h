/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-21
 * SPDX-License-Identifier: MIT
 */

/* What sysinstall's files share. See main.c. */

#ifndef _SYSINSTALL_H_
#define _SYSINSTALL_H_

#include <sys/types.h>
#include <sys/stat.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/*
 * The base's own places, relative to the root it is on, which is the
 * working directory: /, or the new root of -n (newroot.c). The keys and
 * the configuration are always the running system's.
 */
#define DB_DIR          "var/adm/sysinstall"
#define STAGING         "var/adm/staging"
#define PREVIOUS        "var/adm/previous"
#define UNDO            "var/adm/previous.new"
#define KEY_DIR         "/usr/share/sysinstall/keys"
#define CONF            "/etc/sysinstall.conf"

#define HASH_LEN        32
#define HASH_HEX        (2 * HASH_LEN + 1)
#define NAME_LEN        32
#define MAX_SETS        64
#define MANIFEST_MAX    (32 * 1024 * 1024)

/* An entry of a manifest. */
enum etype {
        E_DIR = 'd',
        E_FILE = 'f',
        E_CONF = 'c',           /* in /etc: a changed one is left alone */
        E_STATE = 's',          /* made if missing, and never touched */
        E_LINK = 'h',           /* a hard link to target, an E_FILE */
        E_SYM = 'l'             /* a symbolic link, to target */
};

struct entry {
        char            type;
        mode_t          mode;
        uid_t           uid;
        gid_t           gid;
        off_t           size;
        uint8_t         hash[HASH_LEN];
        const char      *target;
        const char      *path;          /* without the leading slash */
};

struct manifest {
        char            name[NAME_LEN];
        char            release[NAME_LEN];
        uint64_t        build;
        const char      *title;
        const char      *license;
        int             essential;
        const char      *requires[MAX_SETS];
        int             nrequires;
        struct entry    *entries;       /* sorted by path */
        size_t          nentries;
        char            *text;          /* the file; the strings are in it */
        const char      *raw;           /* the file, as it was */
        size_t          rawlen;
        uint8_t         hash[HASH_LEN];
};

struct sets {
        struct manifest *set[MAX_SETS];
        int             n;
};

/* main.c */
void note(const char *, ...) __attribute__((format(printf, 1, 2)));
void warn_(const char *, ...) __attribute__((format(printf, 1, 2)));
void die(const char *, ...) __attribute__((format(printf, 1, 2),
    noreturn));

/* util.c: all but the reading and hashing end the program on an error */
void *xmalloc(size_t);
void *xrealloc(void *, size_t);
char *xstrdup(const char *);
char *path_of(const char *, const char *);
char *read_file(const char *, size_t, size_t *);        /* NULL, errno */
int hash_file(const char *, uint8_t [HASH_LEN]);        /* -1, errno */
void hash_mem(const void *, size_t, uint8_t [HASH_LEN]);
void hash_hex(const uint8_t [HASH_LEN], char [HASH_HEX]);
int hash_parse(const char *, uint8_t [HASH_LEN]);
int parse_num(const char *, int, uint64_t, uint64_t *);
int path_ok(const char *);
void make_parents(const char *);
void write_file(const char *, const void *, size_t);
int copy_file(const char *, const char *, mode_t);      /* -1, errno */
void remove_tree(const char *);
char *next_word(char **);
int run_prog(const char *, const char *, const char *);

/* manifest.c */
struct manifest *manifest_parse(char *, size_t, const char *, const char **);
struct entry *manifest_find(const struct manifest *, const char *);
void sets_load(struct sets *);
struct manifest *sets_find(const struct sets *, const char *);
void sets_add(struct sets *, struct manifest *);
void sets_drop(struct sets *, const char *);
struct entry *sets_entry(const struct sets *, const char *,
    struct manifest **);
void sets_check(const struct sets *);

/* release.c */
struct release;
struct release *release_open(const char *);
struct manifest *release_manifest(struct release *, const char *);
int release_name(const struct release *, int, const char **);
const char *release_label(const struct release *);
int release_archive(struct release *, const char *);
const char *arch_name(void);

/* plan.c */
int same_entry(const char *, const struct entry *);
enum kind { K_INSTALL, K_DELETE, K_UPGRADE };
int stage(enum kind, const struct sets *, const struct sets *,
    struct release *);
int staged(void);
void cancel(void);
void rollback(void);
void recover(void);

/* apply.c */
#define STATE_READY     "ready"
#define STATE_APPLIED   "applied"
int apply(int);
void set_state(const char *);

/* boot.c */
int boot_present(void);
void boot_stage(const char *, const char *, uint64_t);
void boot_cancel(void);
int boot_running(uint64_t);

/* newroot.c */
extern int other_root;
void newroot_open(const char *);
void newroot_boot(const struct sets *, const struct sets *);

/* verify.c */
int verify(const struct manifest *);

#endif /* _SYSINSTALL_H_ */
