/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-21
 * SPDX-License-Identifier: MIT
 */

/*
 * Working out a change and staging it: what differs between the system
 * and the filesets it is to have, compared file by file, so that a file
 * that is right already is left alone and one that was damaged is put
 * right.
 */

#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <unistd.h>

#include "archive.h"
#include "archive_entry.h"
#include "pksig_sha2.h"
#include "plan.h"

void
plan_add(struct plan *p, char type, const char *path)
{
        struct op *op;

        if (p->nops == p->room) {
                p->room = p->room == 0 ? 256 : p->room * 2;
                p->ops = xrealloc(p->ops, p->room * sizeof(*p->ops));
        }
        op = &p->ops[p->nops++];
        memset(op, 0, sizeof(*op));
        op->type = type;
        op->path = xstrdup(path);
}

struct op *
plan_last(struct plan *p)
{
        return &p->ops[p->nops - 1];
}

/* A fileset's manifest before (now) or after the change; NULL: none. */
void
plan_set(struct plan *p, int now, const char *name, const uint8_t *hash)
{
        char hex[HASH_HEX] = "-";
        char *line = now ? p->now[p->nnow++] : p->set[p->nset++];

        if (hash != NULL)
                hash_hex(hash, hex);
        snprintf(line, sizeof(p->now[0]), "%s %s", name, hex);
}

void
plan_write(const struct plan *p, const char *path)
{
        char hex[HASH_HEX], *text;
        const struct op *op;
        size_t i, len;
        FILE *f;
        int k;

        if ((f = open_memstream(&text, &len)) == NULL)
                die("out of memory");
        fprintf(f, "belka-plan 1\nkind %s\n", p->kind);
        for (k = 0; k < p->nnow; k++)
                fprintf(f, "now %s\n", p->now[k]);
        for (k = 0; k < p->nset; k++)
                fprintf(f, "set %s\n", p->set[k]);
        for (i = 0; i < p->nops; i++) {
                op = &p->ops[i];
                fprintf(f, "%c ", op->type);
                if (op->type == 'm')
                        fprintf(f, "%04o %u %u ", (unsigned)op->mode,
                            (unsigned)op->uid, (unsigned)op->gid);
                if (op->type == 'q' || op->type == 'y') {
                        hash_hex(op->hash, hex);
                        fprintf(f, "%s ", op->nohash ? "-" : hex);
                }
                fprintf(f, "%s\n", op->path);
        }
        if (fclose(f) != 0)
                die("out of memory");
        write_file(path, text, len);
        free(text);
}

static int
read_op(struct plan *p, char *line)
{
        char *word = next_word(&line), *path;
        uint64_t mode = 0, uid = 0, gid = 0;
        uint8_t hash[HASH_LEN] = { 0 };
        int nohash = 0;
        char type = word != NULL ? word[0] : '\0';

        if (type == '\0' || word[1] != '\0' || strchr("mpqxyr", type) == NULL)
                return -1;
        if (type == 'm' && (parse_num(next_word(&line), 8, 07777, &mode) ||
            parse_num(next_word(&line), 10, INT32_MAX, &uid) ||
            parse_num(next_word(&line), 10, INT32_MAX, &gid)))
                return -1;
        if (type == 'q' || type == 'y') {
                if ((word = next_word(&line)) == NULL)
                        return -1;
                if (strcmp(word, "-") == 0)
                        nohash = 1;
                else if (hash_parse(word, hash) != 0)
                        return -1;
        }
        if ((path = next_word(&line)) == NULL || line != NULL ||
            !path_ok(path))
                return -1;
        plan_add(p, type, path);
        plan_last(p)->mode = (mode_t)mode;
        plan_last(p)->uid = (uid_t)uid;
        plan_last(p)->gid = (gid_t)gid;
        plan_last(p)->nohash = nohash;
        memcpy(plan_last(p)->hash, hash, HASH_LEN);
        return 0;
}

struct plan *
plan_read(const char *path)
{
        struct plan *p = xmalloc(sizeof(*p));
        char *text, *line, *next;
        size_t len;
        int lineno = 0;

        memset(p, 0, sizeof(*p));
        if ((text = read_file(path, MANIFEST_MAX, &len)) == NULL)
                die("/%s: %s", path, strerror(errno));
        for (line = text; line < text + len; line = next) {
                if ((next = strchr(line, '\n')) == NULL)
                        goto bad;
                *next++ = '\0';
                if (++lineno == 1) {
                        if (strcmp(line, "belka-plan 1") != 0)
                                goto bad;
                } else if (strncmp(line, "kind ", 5) == 0) {
                        if (strlen(line + 5) >= sizeof(p->kind))
                                goto bad;
                        strcpy(p->kind, line + 5);
                } else if (strncmp(line, "now ", 4) == 0) {
                        if (p->nnow == MAX_SETS ||
                            strlen(line + 4) >= sizeof(p->now[0]))
                                goto bad;
                        strcpy(p->now[p->nnow++], line + 4);
                } else if (strncmp(line, "set ", 4) == 0) {
                        if (p->nset == MAX_SETS ||
                            strlen(line + 4) >= sizeof(p->set[0]))
                                goto bad;
                        strcpy(p->set[p->nset++], line + 4);
                } else if (read_op(p, line) != 0)
                        goto bad;
        }
        if (p->kind[0] == '\0')
                goto bad;
        free(text);
        return p;
bad:
        die("/%s: not understood", path);
}

/* The change being worked out. */
static struct plan plan;
static off_t space;             /* what its files take */

static int
in_etc(const char *path)
{
        return strncmp(path, "etc/", 4) == 0;
}

static int
same_file(const struct entry *e, const struct stat *st, const char *live)
{
        uint8_t hash[HASH_LEN];

        return S_ISREG(st->st_mode) && st->st_size == e->size &&
            hash_file(live, hash) == 0 &&
            memcmp(hash, e->hash, HASH_LEN) == 0;
}

static int
same_link(const struct entry *e, const struct stat *st, const char *live)
{
        char target[PATH_MAX];
        ssize_t n;

        return S_ISLNK(st->st_mode) && (n = readlink(live, target,
            sizeof(target))) != -1 && (size_t)n == strlen(e->target) &&
            memcmp(target, e->target, (size_t)n) == 0;
}

/* Whether what is at live is e, an f, c or l, as the manifest has it. */
int
same_entry(const char *live, const struct entry *e)
{
        struct stat st;

        if (lstat(live, &st) == -1)
                return 0;
        if (e->type == E_SYM)
                return same_link(e, &st, live);
        return (st.st_mode & 07777) == e->mode && st.st_uid == e->uid &&
            st.st_gid == e->gid && same_file(e, &st, live);
}

/*
 * What to do for entry i of m, whose fileset had old before (NULL if it
 * is new). want[i] is set if its file is to be staged.
 */
static void
plan_entry(const struct manifest *m, size_t i, const struct sets *before,
    const struct manifest *old, char *want)
{
        const struct entry *e = &m->entries[i], *o, *t;
        char *live = xstrdup(e->path), *tlive;
        struct stat st, tst;
        int there = lstat(live, &st) == 0;

        o = old != NULL ? manifest_find(old, e->path) : NULL;
        if (o == NULL)
                o = sets_entry(before, e->path, NULL);
        if (e->type != E_DIR && there && S_ISDIR(st.st_mode))
                die("/%s is a directory, where %s has a file", live, m->name);
        switch (e->type) {
        case E_DIR:
                if (there && stat(live, &st) == 0 && !S_ISDIR(st.st_mode))
                        die("/%s is in the way of %s's directory", live,
                            m->name);
                if (!there || (o != NULL && o->type == E_DIR &&
                    (o->mode != e->mode || o->uid != e->uid ||
                    o->gid != e->gid))) {
                        plan_add(&plan, 'm', e->path);
                        plan_last(&plan)->mode = e->mode;
                        plan_last(&plan)->uid = e->uid;
                        plan_last(&plan)->gid = e->gid;
                }
                break;
        case E_STATE:
                if (!there) {
                        plan_add(&plan, 'q', e->path);
                        plan_last(&plan)->nohash = 1;
                        want[i] = 1;
                }
                break;
        case E_CONF:
                if (!there) {
                        /* One removed here stays removed. */
                        if (o != NULL)
                                break;
                        plan_add(&plan, 'q', e->path);
                        plan_last(&plan)->nohash = 1;
                        want[i] = 1;
                } else if (!same_file(e, &st, live) &&
                    (o == NULL || o->type != E_CONF ||
                    memcmp(o->hash, e->hash, HASH_LEN) != 0)) {
                        /* A changed one gets the new beside it. */
                        plan_add(&plan, 'q', e->path);
                        if (o != NULL && o->type == E_CONF)
                                memcpy(plan_last(&plan)->hash, o->hash,
                                    HASH_LEN);
                        else
                                plan_last(&plan)->nohash = 1;
                        want[i] = 1;
                }
                break;
        case E_FILE:
        case E_SYM:
                if (same_entry(live, e))
                        break;
                if (e->type == E_SYM && in_etc(e->path) && o != NULL &&
                    (!there || o->type != E_SYM || !same_link(o, &st, live)))
                        break;
                if (there && o == NULL)
                        die("/%s is there already, and is no fileset's: "
                            "move it away first", live);
                plan_add(&plan, 'p', e->path);
                want[i] = 1;
                break;
        case E_LINK:
                t = manifest_find(m, e->target);
                tlive = xstrdup(e->target);
                if (!want[t - m->entries] && there &&
                    lstat(tlive, &tst) == 0 && tst.st_ino == st.st_ino &&
                    tst.st_dev == st.st_dev) {
                        free(tlive);
                        break;
                }
                free(tlive);
                if (there && o == NULL)
                        die("/%s is there already, and is no fileset's: "
                            "move it away first", live);
                plan_add(&plan, 'p', e->path);
                want[i] = 1;
                break;
        }
        if (want[i] && e->type != E_LINK && e->type != E_SYM)
                space += e->size + 4096;
        free(live);
}

/* What m had that no fileset has any more. */
static void
plan_removals(const struct manifest *m, const struct sets *after, int dirs)
{
        const struct entry *e;
        struct stat st;
        char *live;
        size_t i;

        for (i = m->nentries; i-- > 0;) {
                e = &m->entries[i];
                if ((e->type == E_DIR) != dirs || e->type == E_STATE ||
                    sets_entry(after, e->path, NULL) != NULL)
                        continue;
                live = xstrdup(e->path);
                if (lstat(live, &st) == -1) {
                        free(live);
                        continue;
                }
                if (e->type == E_DIR) {
                        if (S_ISDIR(st.st_mode))
                                plan_add(&plan, 'r', e->path);
                } else if (S_ISDIR(st.st_mode))
                        warn_("/%s is a directory now, and stays", live);
                else if (e->type == E_CONF) {
                        plan_add(&plan, 'y', e->path);
                        memcpy(plan_last(&plan)->hash, e->hash, HASH_LEN);
                } else if (e->type != E_SYM || same_link(e, &st, live))
                        plan_add(&plan, 'x', e->path);
                free(live);
        }
}

/* The staged files of m that want says, from its archive. */
static void
unpack(struct release *r, const struct manifest *m, char *want)
{
        static uint8_t buf[65536];
        uint8_t hash[HASH_LEN];
        struct archive_entry *ae;
        struct timeval tv[2];
        const struct entry *e;
        struct archive *a;
        const char *path;
        char *new, *target;
        SHA2_CTX ctx;
        ssize_t n, w, off;
        off_t size;
        size_t i, left = 0;
        int fd, out, error;

        for (i = 0; i < m->nentries; i++)
                if (want[i] && m->entries[i].type != E_LINK &&
                    m->entries[i].type != E_SYM)
                        left++;
        if (left > 0) {
                fd = release_archive(r, m->name);
                if ((a = archive_read_new()) == NULL)
                        die("out of memory");
                archive_read_support_filter_zstd(a);
                archive_read_support_format_tar(a);
                if (archive_read_open_fd(a, fd, 65536) != ARCHIVE_OK)
                        die("%s: %s", m->name, archive_error_string(a));
                while (left > 0 && (error = archive_read_next_header(a,
                    &ae)) != ARCHIVE_EOF) {
                        if (error != ARCHIVE_OK && error != ARCHIVE_WARN)
                                die("%s: %s", m->name,
                                    archive_error_string(a));
                        if ((path = archive_entry_pathname(ae)) == NULL ||
                            (e = manifest_find(m, path)) == NULL ||
                            !want[i = (size_t)(e - m->entries)] ||
                            e->type == E_LINK || e->type == E_SYM ||
                            archive_entry_hardlink(ae) != NULL ||
                            archive_entry_filetype(ae) != AE_IFREG)
                                continue;
                        new = path_of(STAGING "/files", e->path);
                        make_parents(new);
                        if ((out = open(new, O_WRONLY | O_CREAT | O_EXCL |
                            O_CLOEXEC, 0600)) == -1)
                                die("/%s: %s", new, strerror(errno));
                        SHA256Init(&ctx);
                        size = 0;
                        while ((n = archive_read_data(a, buf,
                            sizeof(buf))) > 0) {
                                SHA256Update(&ctx, buf, (size_t)n);
                                if ((size += n) > e->size)
                                        break;
                                for (off = 0; off < n; off += w)
                                        if ((w = write(out, buf + off,
                                            (size_t)(n - off))) == -1)
                                                die("/%s: %s", new,
                                                    strerror(errno));
                        }
                        SHA256Final(hash, &ctx);
                        if (n < 0 || size != e->size ||
                            memcmp(hash, e->hash, HASH_LEN) != 0)
                                die("%s: /%s is not the manifest's", m->name,
                                    e->path);
                        if (fchown(out, e->uid, e->gid) == -1 ||
                            fchmod(out, e->mode) == -1 || close(out) == -1)
                                die("/%s: %s", new, strerror(errno));
                        memset(tv, 0, sizeof(tv));
                        tv[0].tv_sec = tv[1].tv_sec = archive_entry_mtime(ae);
                        (void)utimes(new, tv);
                        free(new);
                        want[i] = 2;
                        left--;
                }
                archive_read_free(a);
                close(fd);
                if (left > 0)
                        die("%s: the archive lacks files of its manifest",
                            m->name);
        }
        for (i = 0; i < m->nentries; i++) {
                e = &m->entries[i];
                if (!want[i] || (e->type != E_LINK && e->type != E_SYM))
                        continue;
                new = path_of(STAGING "/files", e->path);
                make_parents(new);
                if (e->type == E_SYM)
                        error = symlink(e->target, new);
                else {
                        size_t t = (size_t)(manifest_find(m, e->target) -
                            m->entries);

                        /* The staged file, or the one it is to join. */
                        target = want[t] ? path_of(STAGING "/files", e->target) :
                            xstrdup(e->target);
                        error = link(target, new);
                        free(target);
                }
                if (error == -1)
                        die("/%s: %s", new, strerror(errno));
                free(new);
        }
}

int
staged(void)
{
        return access(STAGING "/state", F_OK) == 0;
}

/* A staging that failed leaves nothing. */
static void
unstage(void)
{
        if (!staged())
                remove_tree(STAGING);
}

static void
start_staging(void)
{
        if (staged())
                die("a change is staged already: restart the system to make "
                    "it, or forget it (sysinstall -c)");
        remove_tree(STAGING);
        remove_tree(UNDO);
        atexit(unstage);
        if (mkdir(STAGING, 0700) == -1 ||
            mkdir(STAGING "/files", 0700) == -1)
                die("/%s: %s", STAGING, strerror(errno));
}

/* If the kernel is among what is staged, put it where it is booted. */
static void
stage_kernel(uint64_t build)
{
        static const char kernel[] = STAGING "/files/stand/belka";
        static const char loader[] = STAGING "/files/stand/BOOTX64.EFI";
        char line[32];

        if (access(kernel, F_OK) == -1)
                return;
        if (!boot_present()) {
                warn_("no boot partition in /etc/vfstab (/stand/efi): the "
                    "new kernel goes to /stand only");
                return;
        }
        snprintf(line, sizeof(line), "%ju\n", (uintmax_t)build);
        write_file(STAGING "/boot", line, strlen(line));
        boot_stage(kernel, access(loader, F_OK) == 0 ? loader : NULL, build);
}

/*
 * Stage the change from the filesets before to those after, the new ones
 * from r. Returns 0 if there is nothing to change.
 */
int
stage(enum kind kind, const struct sets *before, const struct sets *after,
    struct release *r)
{
        static const char *const kinds[] = { "install", "delete", "upgrade" };
        const struct manifest *m, *old, *k;
        char *want[MAX_SETS] = { NULL }, *path;
        struct statvfs vfs;
        struct stat root, st;
        size_t i, j;
        int n;

        sets_check(after);
        memset(&plan, 0, sizeof(plan));
        strcpy(plan.kind, kinds[kind]);
        /* A fileset is to change if its manifest is not the one loaded. */
        for (n = 0; n < after->n; n++) {
                m = after->set[n];
                if ((old = sets_find(before, m->name)) == m)
                        continue;
                want[n] = xmalloc(m->nentries);
                memset(want[n], 0, m->nentries);
                for (i = 0; i < m->nentries; i++) {
                        /* Hard links after what they are links to. */
                        if (m->entries[i].type != E_LINK)
                                plan_entry(m, i, before, old, want[n]);
                }
                for (i = 0; i < m->nentries; i++)
                        if (m->entries[i].type == E_LINK)
                                plan_entry(m, i, before, old, want[n]);
                for (j = 0; j < (size_t)after->n; j++) {
                        if (after->set[j] == m)
                                continue;
                        for (i = 0; i < m->nentries; i++)
                                if (m->entries[i].type != E_DIR &&
                                    manifest_find(after->set[j],
                                    m->entries[i].path) != NULL)
                                        die("/%s is both %s's and %s's",
                                            m->entries[i].path, m->name,
                                            after->set[j]->name);
                }
        }
        for (n = 0; n < before->n; n++)
                if (sets_find(after, before->set[n]->name) != before->set[n])
                        plan_removals(before->set[n], after, 0);
        for (n = 0; n < before->n; n++)
                if (sets_find(after, before->set[n]->name) != before->set[n])
                        plan_removals(before->set[n], after, 1);
        /* The manifests, last. */
        for (n = 0; n < after->n; n++) {
                m = after->set[n];
                if ((old = sets_find(before, m->name)) == m)
                        continue;
                plan_set(&plan, 1, m->name, old != NULL ? old->hash : NULL);
                plan_set(&plan, 0, m->name, m->hash);
                if (old != NULL && memcmp(old->hash, m->hash, HASH_LEN) == 0)
                        continue;
                path = path_of(DB_DIR, m->name);
                plan_add(&plan, 'p', path);
                free(path);
        }
        for (n = 0; n < before->n; n++) {
                m = before->set[n];
                if (sets_find(after, m->name) != NULL)
                        continue;
                plan_set(&plan, 1, m->name, m->hash);
                plan_set(&plan, 0, m->name, NULL);
                path = path_of(DB_DIR, m->name);
                plan_add(&plan, 'x', path);
                free(path);
        }
        if (plan.nops == 0)
                return 0;

        start_staging();
        /* Files are put in place by renaming: one file system only. */
        if (stat(STAGING, &root) == -1)
                die("/%s: %s", STAGING, strerror(errno));
        for (n = 0; n < after->n; n++)
                for (i = 0; want[n] != NULL && i < after->set[n]->nentries;
                    i++) {
                        if (after->set[n]->entries[i].type != E_DIR)
                                continue;
                        path = xstrdup(after->set[n]->entries[i].path);
                        if (stat(path, &st) == 0 && st.st_dev != root.st_dev)
                                for (j = i + 1; j < after->set[n]->nentries;
                                    j++) {
                                        const char *p =
                                            after->set[n]->entries[j].path;
                                        size_t len = strlen(path);

                                        if (strncmp(p, path, len) == 0 &&
                                            p[len] == '/' && want[n][j])
                                                die("/%s is another file "
                                                    "system: the base has to "
                                                    "be on one", path);
                                }
                        free(path);
                }
        if (statvfs(STAGING, &vfs) == 0 && (uint64_t)vfs.f_bavail *
            vfs.f_frsize < (uint64_t)space + (4 << 20))
                die("not enough room: the change needs %ju MB free",
                    (uintmax_t)(space >> 20) + 5);
        for (n = 0; n < after->n; n++) {
                if (want[n] == NULL)
                        continue;
                m = after->set[n];
                unpack(r, m, want[n]);
                path = path_of(STAGING "/files/" DB_DIR, m->name);
                make_parents(path);
                write_file(path, m->raw, m->rawlen);
                free(path);
                free(want[n]);
        }
        plan_write(&plan, STAGING "/plan");
        /* In another root, newroot.c puts it where it is booted. */
        if (!other_root && (k = sets_find(after, "kernel")) != NULL)
                stage_kernel(k->build);
        set_state(STATE_READY);
        return 1;
}

/* Forget what is staged. */
void
cancel(void)
{
        struct plan *p;

        if (!staged())
                die("nothing is staged");
        if (access(UNDO "/plan", F_OK) == 0)
                die("the staged change is partly made: finish it "
                    "(sysinstall -a), then go back (sysinstall -b)");
        p = plan_read(STAGING "/plan");
        boot_cancel();
        if (unlink(STAGING "/state") == -1)
                die("/%s/state: %s", STAGING, strerror(errno));
        sync();
        if (strcmp(p->kind, "back") == 0) {
                (void)unlink(STAGING "/boot");
                if (rename(STAGING, PREVIOUS) == -1)
                        die("/%s: %s", PREVIOUS, strerror(errno));
        } else
                remove_tree(STAGING);
        sync();
}

/*
 * PREVIOUS becomes STAGING to go back to it. If that did not get as far as
 * a state, it is still the previous system.
 */
void
recover(void)
{
        struct plan *p;

        if (staged() || access(STAGING "/plan", F_OK) == -1 ||
            access(PREVIOUS, F_OK) == 0)
                return;
        p = plan_read(STAGING "/plan");
        if (strcmp(p->kind, "back") == 0)
                (void)rename(STAGING, PREVIOUS);
}

/* Stage the way back to what the last upgrade replaced. */
void
rollback(void)
{
        struct sets sets;
        struct manifest *m;
        const struct manifest *kernel;
        struct plan *p;
        const char *why;
        char *line, *name, *path, *text;
        uint8_t hash[HASH_LEN];
        size_t len;
        int i, same;

        if (staged())
                start_staging();        /* which says so */
        if (access(PREVIOUS "/plan", F_OK) == -1)
                die("there is no earlier system kept to go back to");
        p = plan_read(PREVIOUS "/plan");
        sets_load(&sets);
        for (i = 0; i < p->nnow; i++) {
                line = p->now[i];
                name = next_word(&line);
                m = sets_find(&sets, name);
                same = line != NULL && (strcmp(line, "-") == 0 ? m == NULL :
                    m != NULL && hash_parse(line, hash) == 0 &&
                    memcmp(hash, m->hash, HASH_LEN) == 0);
                if (!same)
                        die("cannot go back: %s was installed, deleted or "
                            "changed since", name);
        }
        for (i = 0; i < p->nset; i++) {
                line = p->set[i];
                name = next_word(&line);
                if (line != NULL && strcmp(line, "-") == 0) {
                        sets_drop(&sets, name);
                        continue;
                }
                path = path_of(PREVIOUS "/files" DB_DIR, name);
                if ((text = read_file(path, MANIFEST_MAX, &len)) == NULL) {
                        /* One that the change left as it was. */
                        if (errno == ENOENT && sets_find(&sets, name) != NULL)
                                continue;
                        die("/%s: %s", path, strerror(errno));
                }
                if ((m = manifest_parse(text, len, name, &why)) == NULL)
                        die("/%s: %s", path, why);
                sets_add(&sets, m);
                note("%s: back to %s (%ju)", m->name, m->release,
                    (uintmax_t)m->build);
                free(path);
        }
        sets_check(&sets);
        remove_tree(STAGING);
        atexit(recover);
        if (rename(PREVIOUS, STAGING) == -1)
                die("/%s: %s", STAGING, strerror(errno));
        if ((kernel = sets_find(&sets, "kernel")) != NULL)
                stage_kernel(kernel->build);
        set_state(STATE_READY);
}
