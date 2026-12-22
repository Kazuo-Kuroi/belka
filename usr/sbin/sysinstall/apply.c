/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-21
 * SPDX-License-Identifier: MIT
 */

/*
 * Carrying out what is staged, so that being cut short anywhere does no
 * harm: run again, it goes on from where it was.
 *
 * STAGING/state says how far it has got. "ready": the plan is whole and
 * on the disk. Its inverse is written first, to UNDO, once, while the
 * system is still as it was; then each step is done. A step puts a file
 * in place with one rename, having first given the old one a second name
 * under UNDO, so every path always names the old file or the new. A step
 * whose staged file is gone has been done. "applied": every step is
 * done; what is left is to make UNDO the previous system, and to remove
 * STAGING.
 */

#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "plan.h"

/*
 * For the tests: SYSINSTALL_CUT=N ends the program, as a power cut would,
 * at the Nth place where that could matter.
 */
static void
cut_here(void)
{
        static long left = -1;
        const char *s;

        if (left == -1)
                left = (s = getenv("SYSINSTALL_CUT")) != NULL ? atol(s) : 0;
        if (left > 0 && --left == 0)
                _exit(9);
}

void
set_state(const char *state)
{
        char line[16];

        /* All it speaks of is on the disk before it is. */
        sync();
        snprintf(line, sizeof(line), "%s\n", state);
        write_file(STAGING "/state", line, strlen(line));
        sync();
}

static int
state_is(const char *state)
{
        char *text = read_file(STAGING "/state", 64, NULL);
        size_t n = strlen(state);
        int is = text != NULL && strncmp(text, state, n) == 0 &&
            text[n] == '\n';

        free(text);
        return is;
}

static int
exists(const char *path)
{
        struct stat st;

        if (lstat(path, &st) == 0)
                return 1;
        if (errno != ENOENT && errno != ENOTDIR)
                die("/%s: %s", path, strerror(errno));
        return 0;
}

/* Whether what is at live is what op, a q or y, was made for. */
static int
as_expected(const struct op *op, const char *live)
{
        uint8_t hash[HASH_LEN];
        struct stat st;

        if (lstat(live, &st) == -1)
                return op->nohash;
        return !op->nohash && S_ISREG(st.st_mode) &&
            hash_file(live, hash) == 0 &&
            memcmp(hash, op->hash, HASH_LEN) == 0;
}

static void
add_y(struct plan *u, const char *path, const uint8_t *hash)
{
        plan_add(u, 'y', path);
        memcpy(plan_last(u)->hash, hash, HASH_LEN);
}

/* The plan that undoes p, from the system as it is now. */
static void
write_undo(const struct plan *p)
{
        struct plan *u = xmalloc(sizeof(*u));
        const struct op *op;
        uint8_t hash[HASH_LEN];
        char *live, *new, *to;
        struct stat st;
        size_t i;
        int k;

        memset(u, 0, sizeof(*u));
        strcpy(u->kind, "back");
        memcpy(u->now, p->set, sizeof(u->now));
        memcpy(u->set, p->now, sizeof(u->set));
        u->nnow = p->nset;
        u->nset = p->nnow;
        /* Directories to make first, those above others before them. */
        for (i = p->nops; i-- > 0;) {
                op = &p->ops[i];
                live = xstrdup(op->path);
                if (op->type == 'r' && lstat(live, &st) == 0) {
                        plan_add(u, 'm', op->path);
                        plan_last(u)->mode = st.st_mode & 07777;
                        plan_last(u)->uid = st.st_uid;
                        plan_last(u)->gid = st.st_gid;
                }
                free(live);
        }
        for (i = 0; i < p->nops; i++) {
                op = &p->ops[i];
                live = xstrdup(op->path);
                new = path_of(STAGING "/files", op->path);
                switch (op->type) {
                case 'm':
                        if (stat(live, &st) == -1)
                                break;
                        plan_add(u, 'm', op->path);
                        plan_last(u)->mode = st.st_mode & 07777;
                        plan_last(u)->uid = st.st_uid;
                        plan_last(u)->gid = st.st_gid;
                        break;
                case 'p':
                        plan_add(u, exists(live) ? 'p' : 'x', op->path);
                        break;
                case 'q':
                        if (hash_file(new, hash) == -1)
                                die("/%s: %s", new, strerror(errno));
                        if (!as_expected(op, live)) {
                                to = xmalloc(strlen(op->path) + 5);
                                sprintf(to, "%s.new", op->path);
                                add_y(u, to, hash);
                        } else if (op->nohash)
                                add_y(u, op->path, hash);
                        else {
                                plan_add(u, 'q', op->path);
                                memcpy(plan_last(u)->hash, hash, HASH_LEN);
                        }
                        break;
                case 'x':
                        if (exists(live))
                                plan_add(u, 'p', op->path);
                        break;
                case 'y':
                        if (as_expected(op, live)) {
                                plan_add(u, 'q', op->path);
                                plan_last(u)->nohash = 1;
                        }
                        break;
                }
                free(live);
                free(new);
        }
        /* And those it makes, to remove, the deepest first. */
        for (i = p->nops; i-- > 0;) {
                op = &p->ops[i];
                live = xstrdup(op->path);
                if (op->type == 'm' && !exists(live))
                        plan_add(u, 'r', op->path);
                free(live);
        }
        remove_tree(UNDO);
        for (k = 0; k < 2; k++)
                if (mkdir(k == 0 ? UNDO : UNDO "/files", 0700) == -1)
                        die("/%s: %s", UNDO, strerror(errno));
        plan_write(u, UNDO "/plan");
        free(u->ops);
        free(u);
}

/* A second name for what is at live, in UNDO; none if there is one. */
static void
save(const char *live, const char *path)
{
        char *to = path_of(UNDO "/files", path), target[PATH_MAX];
        struct stat st;
        ssize_t n;

        if (lstat(live, &st) == 0 && !exists(to)) {
                make_parents(to);
                if (S_ISLNK(st.st_mode)) {
                        if ((n = readlink(live, target,
                            sizeof(target) - 1)) == -1)
                                die("/%s: %s", live, strerror(errno));
                        target[n] = '\0';
                        if (symlink(target, to) == -1)
                                die("/%s: %s", to, strerror(errno));
                } else if (link(live, to) == -1)
                        die("/%s: %s", to, strerror(errno));
                cut_here();
        }
        free(to);
}

static void
put(const char *path, const char *live)
{
        char *new = path_of(STAGING "/files", path);

        if (rename(new, live) == -1)
                die("/%s: %s", live, strerror(errno));
        cut_here();
        /* A rename to another name of the same file does nothing. */
        if (unlink(new) == -1 && errno != ENOENT)
                die("/%s: %s", new, strerror(errno));
        free(new);
}

static void
step(const struct op *op)
{
        char *live = xstrdup(op->path), *side;
        char *new = path_of(STAGING "/files", op->path);

        switch (op->type) {
        case 'm':
                if (mkdir(live, 0700) == -1 && errno != EEXIST)
                        die("/%s: %s", live, strerror(errno));
                if (chown(live, op->uid, op->gid) == -1 ||
                    chmod(live, op->mode) == -1)
                        die("/%s: %s", live, strerror(errno));
                break;
        case 'q':
                if (exists(new) && !as_expected(op, live)) {
                        side = xmalloc(strlen(live) + 5);
                        sprintf(side, "%s.new", live);
                        note("/%s was changed here: the new one is /%s", live,
                            side);
                        put(op->path, side);
                        free(side);
                        break;
                }
                /* FALLTHROUGH */
        case 'p':
                if (exists(new)) {
                        save(live, op->path);
                        put(op->path, live);
                }
                break;
        case 'y':
                if (!as_expected(op, live)) {
                        if (exists(live))
                                note("/%s was changed here, and stays", live);
                        break;
                }
                /* FALLTHROUGH */
        case 'x':
                if (exists(live)) {
                        save(live, op->path);
                        if (unlink(live) == -1)
                                die("/%s: %s", live, strerror(errno));
                }
                break;
        case 'r':
                if (rmdir(live) == -1 && errno != ENOTEMPTY &&
                    errno != EEXIST && errno != ENOENT && errno != EBUSY)
                        die("/%s: %s", live, strerror(errno));
                break;
        }
        free(live);
        free(new);
}

/*
 * Apply what is staged. With boot set, a change waiting for a kernel
 * other than the one running is left alone. Returns 1 if the change was
 * made, 0 if there was none to make now.
 */
int
apply(int boot)
{
        struct plan *p;
        uint64_t build;
        char *text;
        size_t i;
        int keep;

        if (!staged())
                return 0;
        if (access(".", W_OK) == -1) {
                warn_("the staged change is not made: /: %s",
                    strerror(errno));
                return 0;
        }
        p = plan_read(STAGING "/plan");
        keep = strcmp(p->kind, "upgrade") == 0 || strcmp(p->kind, "back") == 0;
        if (!state_is(STATE_APPLIED)) {
                if (!state_is(STATE_READY))
                        die("/%s/state: not understood", STAGING);
                text = read_file(STAGING "/boot", 64, NULL);
                if (boot && text != NULL && !exists(UNDO "/plan")) {
                        text[strcspn(text, "\n")] = '\0';
                        if (parse_num(text, 10, INT64_MAX, &build) != 0)
                                die("/%s/boot: not understood", STAGING);
                        if (!boot_running(build)) {
                                warn_("the staged change waits for its own "
                                    "kernel to be booted (sysinstall -c "
                                    "forgets it)");
                                return 0;
                        }
                }
                free(text);
                if (!exists(UNDO "/plan"))
                        write_undo(p);
                cut_here();
                for (i = 0; i < p->nops; i++) {
                        step(&p->ops[i]);
                        cut_here();
                }
                set_state(STATE_APPLIED);
                cut_here();
        }
        if (exists(UNDO)) {
                if (keep) {
                        remove_tree(PREVIOUS);
                        cut_here();
                        if (rename(UNDO, PREVIOUS) == -1)
                                die("/%s: %s", PREVIOUS, strerror(errno));
                        cut_here();
                } else
                        remove_tree(UNDO);
        }
        sync();
        /* The state goes last, so that a cut here comes back to it. */
        remove_tree(STAGING "/files");
        cut_here();
        if (unlink(STAGING "/state") == -1)
                die("/%s/state: %s", STAGING, strerror(errno));
        cut_here();
        remove_tree(STAGING);
        sync();
        return 1;
}
