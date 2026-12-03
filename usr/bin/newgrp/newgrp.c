/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

#define _GNU_SOURCE

#include <err.h>
#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool
member(const struct group *group, const char *name)
{
        for (char **entry = group->gr_mem; *entry != NULL; ++entry)
                if (strcmp(*entry, name) == 0)
                        return true;
        return false;
}

static bool
has_gid(const gid_t *groups, int count, gid_t gid)
{
        for (int i = 0; i < count; ++i)
                if (groups[i] == gid)
                        return true;
        return false;
}

static void
change_group(gid_t gid)
{
        gid_t real, old, saved;
        int count;
        long limit;
        gid_t *groups;

        if (getresgid(&real, &old, &saved) < 0) {
                warn("getresgid");
                return;
        }
        if (gid == old && gid == real)
                return;
        count = getgroups(0, NULL);
        if (count < 0) {
                warn("getgroups");
                return;
        }
        limit = sysconf(_SC_NGROUPS_MAX);
        groups = calloc((size_t)count + 1, sizeof(*groups));
        if (groups == NULL) {
                warn("calloc");
                return;
        }
        if (count != 0 && getgroups(count, groups) < 0) {
                warn("getgroups");
                free(groups);
                return;
        }

        /* Keep access through the old group when there is room. */
        gid_t retain = has_gid(groups, count, old) ? gid : old;
        bool add = count < limit && !has_gid(groups, count, retain);

        /*
         * Change the primary group first. If the supplementary update
         * fails, the original list is intact and the primary IDs can be
         * restored before dropping privilege.
         */
        if (setgid(gid) < 0) {
                warn("setgid");
        } else if (add) {
                groups[count++] = retain;
                if (setgroups(count, groups) < 0) {
                        warn("setgroups");
                        if (setresgid(real, old, saved) < 0)
                                err(1, "restore group IDs");
                }
        }
        free(groups);
}

int
main(int argc, char **argv)
{
        uid_t uid = getuid();
        bool login = false;
        const struct passwd *pw;
        const char *shell, *base;
        char *arg0;
        const char *groupname = NULL;
        gid_t gid;
        int i = 1;

        if (i < argc &&
            (strcmp(argv[i], "-l") == 0 || strcmp(argv[i], "-") == 0)) {
                login = true;
                ++i;
        }
        if (i < argc && strcmp(argv[i], "--") == 0)
                ++i;
        else if (i < argc && argv[i][0] == '-')
                errx(1, "usage: newgrp [-l] [group]");
        if (i < argc)
                groupname = argv[i++];
        if (i != argc)
                errx(1, "usage: newgrp [-l] [group]");

        errno = 0;
        pw = getpwuid(uid);
        if (pw == NULL) {
                if (errno != 0)
                        err(1, "getpwuid");
                errx(1, "no account for uid %lu", (unsigned long)uid);
        }
        gid = pw->pw_gid;
        if (groupname != NULL) {
                const struct group *group = getgrnam(groupname);
                if (group == NULL) {
                        warnx("%s: unknown group", groupname);
                        goto shell;
                }
                if (uid != 0 && group->gr_gid != pw->pw_gid &&
                    group->gr_gid != getegid() && !member(group, pw->pw_name)) {
                        warnx("%s: permission denied", groupname);
                        goto shell;
                }
                gid = group->gr_gid;
        }
        change_group(gid);

shell:
        if (setuid(uid) < 0 || geteuid() != uid || getuid() != uid)
                err(1, "drop user privileges");
        shell = pw->pw_shell[0] == '/' ? pw->pw_shell : "/bin/sh";
        base = strrchr(shell, '/') + 1;
        if (login) {
                const char *term = getenv("TERM");
                char *saved_term = term == NULL ? NULL : strdup(term);

                if (term != NULL && saved_term == NULL)
                        err(1, "strdup");
                if (clearenv() < 0 || setenv("HOME", pw->pw_dir, 1) < 0 ||
                    setenv("LOGNAME", pw->pw_name, 1) < 0 ||
                    setenv("USER", pw->pw_name, 1) < 0 ||
                    setenv("SHELL", shell, 1) < 0 ||
                    setenv("PATH", "/usr/bin:/bin", 1) < 0 ||
                    (saved_term != NULL && setenv("TERM", saved_term, 1) < 0))
                        err(1, "login environment");
                free(saved_term);
                if (chdir(pw->pw_dir) < 0)
                        err(1, "%s", pw->pw_dir);
                arg0 = malloc(strlen(base) + 2);
                if (arg0 == NULL)
                        err(1, "malloc");
                arg0[0] = '-';
                strcpy(arg0 + 1, base);
                execl(shell, arg0, (char *)NULL);
        } else {
                execl(shell, base, (char *)NULL);
        }
        err(1, "%s", shell);
}
