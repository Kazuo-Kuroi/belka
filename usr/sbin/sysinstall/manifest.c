/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-21
 * SPDX-License-Identifier: MIT
 */

/*
 * Manifests: what a fileset is and every file in it. tools/mkfilesets.sh
 * writes them. A manifest is text, a line for each thing, its words
 * parted by one space:
 *
 *   belka-fileset 1
 *   name world
 *   release 0.3
 *   build 20261221183000          the release's number, its UTC time
 *   arch amd64
 *   title Belka: libc, ...
 *   license custom:various
 *   essential                     it cannot be deleted
 *   requires kernel               one line for each
 *   entries
 *   d MODE UID GID PATH           a directory
 *   f MODE UID GID SIZE SHA256 PATH
 *   c, s                          as f: configuration, and state
 *   h TARGET PATH                 a hard link to an f in this manifest
 *   l TARGET PATH                 a symbolic link
 *
 * Paths have no leading slash and no blanks, and are sorted, bytewise,
 * so a directory comes before what is in it. The installed filesets'
 * manifests are in /var/adm/sysinstall, each under its fileset's name.
 */

#define _DEFAULT_SOURCE

#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "sysinstall.h"

static int
name_ok(const char *s)
{
        return s != NULL && s[0] != '\0' && s[0] != '.' && s[0] != '-' &&
            strlen(s) < NAME_LEN && strchr(s, '/') == NULL &&
            strchr(s, ' ') == NULL;
}

static int
parse_entry(struct entry *e, char *line)
{
        char *word = next_word(&line);
        uint64_t mode, uid, gid, size;

        if (word == NULL || word[0] == '\0' || word[1] != '\0')
                return -1;
        memset(e, 0, sizeof(*e));
        switch (e->type = word[0]) {
        case E_LINK:
        case E_SYM:
                if ((e->target = next_word(&line)) == NULL ||
                    (e->type == E_LINK && !path_ok(e->target)))
                        return -1;
                break;
        case E_DIR:
        case E_FILE:
        case E_CONF:
        case E_STATE:
                if (parse_num(next_word(&line), 8, 07777, &mode) != 0 ||
                    parse_num(next_word(&line), 10, INT32_MAX, &uid) != 0 ||
                    parse_num(next_word(&line), 10, INT32_MAX, &gid) != 0)
                        return -1;
                e->mode = (mode_t)mode;
                e->uid = (uid_t)uid;
                e->gid = (gid_t)gid;
                if (e->type == E_DIR)
                        break;
                if (parse_num(next_word(&line), 10, INT64_MAX, &size) != 0 ||
                    (word = next_word(&line)) == NULL ||
                    hash_parse(word, e->hash) != 0)
                        return -1;
                e->size = (off_t)size;
                break;
        default:
                return -1;
        }
        if ((e->path = next_word(&line)) == NULL || line != NULL ||
            !path_ok(e->path))
                return -1;
        return 0;
}

/*
 * A manifest from its text, which it keeps, and which must be name's.
 * NULL, and what is wrong in *whyp, if it is not one.
 */
struct manifest *
manifest_parse(char *text, size_t len, const char *name, const char **whyp)
{
        struct manifest *m = xmalloc(sizeof(*m));
        char *line = text, *next, *word, *raw;
        struct entry *e, *t;
        size_t room = 0, i;
        int body = 0, arch = 0, lineno = 0;
        uint64_t v;

        memset(m, 0, sizeof(*m));
        raw = xmalloc(len);
        memcpy(raw, text, len);
        m->raw = raw;
        m->rawlen = len;
        hash_mem(text, len, m->hash);
        m->text = text;
        m->title = m->license = "";
        *whyp = "not a manifest";
        if (strlen(text) != len || len == 0 || text[len - 1] != '\n')
                return NULL;
        for (; *line != '\0'; line = next) {
                next = strchr(line, '\n');
                *next++ = '\0';
                if (++lineno == 1) {
                        if (strcmp(line, "belka-fileset 1") != 0)
                                return NULL;
                        continue;
                }
                if (body) {
                        if (m->nentries == room) {
                                room = room == 0 ? 1024 : room * 2;
                                m->entries = xrealloc(m->entries,
                                    room * sizeof(*m->entries));
                        }
                        e = &m->entries[m->nentries];
                        *whyp = "a bad entry";
                        if (parse_entry(e, line) != 0)
                                return NULL;
                        *whyp = "entries out of order";
                        if (m->nentries > 0 &&
                            strcmp(e[-1].path, e->path) >= 0)
                                return NULL;
                        m->nentries++;
                        continue;
                }
                *whyp = "a bad heading";
                if (strcmp(line, "entries") == 0) {
                        body = 1;
                        continue;
                }
                if (strcmp(line, "essential") == 0) {
                        m->essential = 1;
                        continue;
                }
                word = next_word(&line);
                if (word == NULL || line == NULL)
                        return NULL;
                if (strcmp(word, "name") == 0) {
                        if (!name_ok(line))
                                return NULL;
                        strcpy(m->name, line);
                } else if (strcmp(word, "release") == 0) {
                        if (!name_ok(line))
                                return NULL;
                        strcpy(m->release, line);
                } else if (strcmp(word, "build") == 0) {
                        if (parse_num(line, 10, INT64_MAX, &v) != 0 || v == 0)
                                return NULL;
                        m->build = v;
                } else if (strcmp(word, "arch") == 0) {
                        *whyp = "for another machine";
                        if (strcmp(line, arch_name()) != 0)
                                return NULL;
                        arch = 1;
                } else if (strcmp(word, "title") == 0)
                        m->title = line;
                else if (strcmp(word, "license") == 0)
                        m->license = line;
                else if (strcmp(word, "requires") == 0) {
                        if (!name_ok(line) || m->nrequires == MAX_SETS)
                                return NULL;
                        m->requires[m->nrequires++] = line;
                } else
                        return NULL;
        }
        *whyp = "incomplete";
        if (!body || !arch || m->name[0] == '\0' || m->release[0] == '\0' ||
            m->build == 0)
                return NULL;
        *whyp = "another fileset's";
        if (strcmp(m->name, name) != 0)
                return NULL;
        *whyp = "a hard link to nothing";
        for (i = 0; i < m->nentries; i++) {
                e = &m->entries[i];
                if (e->type == E_LINK && ((t = manifest_find(m,
                    e->target)) == NULL || t->type != E_FILE))
                        return NULL;
        }
        *whyp = NULL;
        return m;
}

struct entry *
manifest_find(const struct manifest *m, const char *path)
{
        size_t lo = 0, hi = m->nentries, mid;
        int c;

        while (lo < hi) {
                mid = lo + (hi - lo) / 2;
                if ((c = strcmp(path, m->entries[mid].path)) == 0)
                        return &m->entries[mid];
                if (c < 0)
                        hi = mid;
                else
                        lo = mid + 1;
        }
        return NULL;
}

/* What is installed. */
void
sets_load(struct sets *s)
{
        struct manifest *m;
        struct dirent *de;
        const char *why;
        char *path, *text;
        size_t len;
        DIR *d;

        s->n = 0;
        if ((d = opendir(DB_DIR)) == NULL) {
                if (errno == ENOENT)
                        return;
                die("/%s: %s", DB_DIR, strerror(errno));
        }
        while ((de = readdir(d)) != NULL) {
                if (!name_ok(de->d_name))
                        continue;
                path = path_of(DB_DIR, de->d_name);
                if ((text = read_file(path, MANIFEST_MAX, &len)) == NULL)
                        die("/%s: %s", path, strerror(errno));
                if ((m = manifest_parse(text, len, de->d_name, &why)) == NULL)
                        die("/%s: %s", path, why);
                sets_add(s, m);
                free(path);
        }
        closedir(d);
}

struct manifest *
sets_find(const struct sets *s, const char *name)
{
        int i;

        for (i = 0; i < s->n; i++)
                if (strcmp(s->set[i]->name, name) == 0)
                        return s->set[i];
        return NULL;
}

/* Add m, in its name's order, in place of one of its name. */
void
sets_add(struct sets *s, struct manifest *m)
{
        int i;

        sets_drop(s, m->name);
        if (s->n == MAX_SETS)
                die("too many filesets");
        for (i = s->n++; i > 0 && strcmp(s->set[i - 1]->name, m->name) > 0;
            i--)
                s->set[i] = s->set[i - 1];
        s->set[i] = m;
}

void
sets_drop(struct sets *s, const char *name)
{
        int i;

        for (i = 0; i < s->n; i++)
                if (strcmp(s->set[i]->name, name) == 0) {
                        s->n--;
                        memmove(&s->set[i], &s->set[i + 1],
                            (size_t)(s->n - i) * sizeof(s->set[0]));
                        return;
                }
}

/* The entry for path in any of the filesets, and in which. */
struct entry *
sets_entry(const struct sets *s, const char *path, struct manifest **mp)
{
        struct entry *e;
        int i;

        for (i = 0; i < s->n; i++)
                if ((e = manifest_find(s->set[i], path)) != NULL) {
                        if (mp != NULL)
                                *mp = s->set[i];
                        return e;
                }
        return NULL;
}

/*
 * Each fileset has what it needs: the filesets it requires, from its own
 * release or a later one.
 */
void
sets_check(const struct sets *s)
{
        const struct manifest *m, *r;
        int i, j;

        for (i = 0; i < s->n; i++) {
                m = s->set[i];
                for (j = 0; j < m->nrequires; j++) {
                        r = sets_find(s, m->requires[j]);
                        if (r == NULL)
                                die("%s needs %s", m->name, m->requires[j]);
                        if (r->build < m->build)
                                die("%s of release %s needs %s of that "
                                    "release or later; upgrade first "
                                    "(sysinstall -u)", m->name, m->release,
                                    r->name);
                }
        }
}
