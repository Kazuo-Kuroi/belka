/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-21
 * SPDX-License-Identifier: MIT
 */

/*
 * Whether a fileset's files are as its manifest has them. Configuration
 * is the administrator's to change, or to remove, and so are the links in
 * /etc; state is the system's, and only has to be there.
 */

#define _DEFAULT_SOURCE

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "sysinstall.h"

static int bad;

static void
say(const char *path, const char *what)
{
        printf("%s: %s\n", path, what);
        bad++;
}

static void
check(const struct entry *e)
{
        char *live = path_of("", e->path), *target;
        uint8_t hash[HASH_LEN];
        struct stat st, tst;

        if (lstat(live, &st) == -1) {
                if (e->type != E_CONF)
                        say(live, errno == ENOENT ? "missing" : strerror(errno));
                free(live);
                return;
        }
        switch (e->type) {
        case E_DIR:
                if (stat(live, &st) == -1 || !S_ISDIR(st.st_mode))
                        say(live, "not a directory");
                break;
        case E_CONF:
        case E_STATE:
                break;
        case E_SYM:
                if (strncmp(e->path, "etc/", 4) != 0 && !same_entry(live, e))
                        say(live, "not the link it was");
                break;
        case E_LINK:
                target = path_of("", e->target);
                if (lstat(target, &tst) == -1 || tst.st_ino != st.st_ino ||
                    tst.st_dev != st.st_dev)
                        say(live, "no longer a link to its file");
                free(target);
                break;
        case E_FILE:
                if (!S_ISREG(st.st_mode)) {
                        say(live, "not a file");
                        break;
                }
                if (st.st_uid != e->uid || st.st_gid != e->gid)
                        say(live, "another owner");
                if ((st.st_mode & 07777) != e->mode)
                        say(live, "another mode");
                if (hash_file(live, hash) == -1)
                        say(live, strerror(errno));
                else if (memcmp(hash, e->hash, HASH_LEN) != 0)
                        say(live, "changed");
                break;
        }
        free(live);
}

/* Print what is wrong with m's files, and return how many things are. */
int
verify(const struct manifest *m)
{
        size_t i;

        bad = 0;
        for (i = 0; i < m->nentries; i++)
                check(&m->entries[i]);
        return bad;
}
