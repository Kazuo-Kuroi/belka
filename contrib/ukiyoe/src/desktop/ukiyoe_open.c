/* SPDX-License-Identifier: MIT */
/*
 * ukiyoe-open - open files as the file manager would: by their type,
 * from the filetypes files.
 *
 *   ukiyoe-open [--filetypes PATH] FILE...         open each one
 *   ukiyoe-open [--filetypes PATH] --type FILE...  print each one's type
 *   ukiyoe-open --check PATH                       check a filetypes file
 *
 * Each file's command runs detached through /bin/sh -c, in the home
 * folder, so paths are made absolute first. Exit status: 0 if every file
 * was opened (or printed, or the file checked clean), 1 if any could not
 * be, 2 for bad arguments.
 */
/* Nothing newer than POSIX.1-2001 is used. */
#define _POSIX_C_SOURCE 200112L

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "uk_spawn.h"
#include "ukd_filetypes.h"

#ifndef UKIYOE_INSTALLED_FILETYPES
#define UKIYOE_INSTALLED_FILETYPES NULL
#endif

static const char *prog = "ukiyoe-open";

static void log_msg(void *ud, const char *source, uint32_t line, bool error,
                    const char *msg)
{
    int *errors = ud;
    if (error && errors)
        (*errors)++;
    if (line)
        fprintf(stderr, "%s:%u: %s: %s\n", source, line,
                error ? "error" : "warning", msg);
    else
        fprintf(stderr, "%s: %s: %s\n", source, error ? "error" : "warning",
                msg);
}

static int usage(void)
{
    fprintf(stderr,
            "usage: %s [--filetypes PATH] FILE...\n"
            "       %s [--filetypes PATH] --type FILE...\n"
            "       %s --check PATH\n",
            prog, prog, prog);
    return 2;
}

/* path made absolute (malloc'd), or NULL. */
static char *absolute(const char *path)
{
    if (path[0] == '/') {
        char *s = malloc(strlen(path) + 1);
        if (s)
            strcpy(s, path);
        return s;
    }
    size_t cap = 256;
    char *cwd = NULL;
    for (;;) {
        char *c = realloc(cwd, cap);
        if (!c) {
            free(cwd);
            return NULL;
        }
        cwd = c;
        if (getcwd(cwd, cap))
            break;
        if (errno != ERANGE || cap > (1u << 20)) {
            free(cwd);
            return NULL;
        }
        cap *= 2;
    }
    size_t n = strlen(cwd), m = strlen(path);
    char *s = malloc(n + m + 2);
    if (s) {
        memcpy(s, cwd, n);
        s[n] = '/';
        memcpy(s + n + 1, path, m + 1);
    }
    free(cwd);
    return s;
}

static const char *base_name(const char *path)
{
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/')
        n--;
    const char *b = path + n;
    while (b > path && b[-1] != '/')
        b--;
    return b;
}

static const char *kind_word(ukd_kind k)
{
    switch (k) {
    case UKD_KIND_PROGRAM: return "program";
    case UKD_KIND_FOLDER:  return "folder";
    case UKD_KIND_SPECIAL: return "special";
    default:               return "file";
    }
}

/* Open or print one file. True if done. */
static bool one(const ukd_filetypes *ft, const char *arg, bool print)
{
    if (!*arg) {
        fprintf(stderr, "%s: empty file name\n", prog);
        return false;
    }
    char *path = absolute(arg);
    if (!path) {
        fprintf(stderr, "%s: %s: %s\n", prog, arg, strerror(errno));
        return false;
    }
    bool link = false;
    ukd_kind kind = ukd_file_kind_of(path, &link);
    if (kind == UKD_KIND_SPECIAL && !link && access(path, F_OK) != 0) {
        fprintf(stderr, "%s: %s: %s\n", prog, arg, strerror(errno));
        free(path);
        return false;
    }
    /* The name a folder "x/" or "x/." goes by: its own. */
    char name[4096];
    snprintf(name, sizeof name, "%s", base_name(path));
    char *slash = strchr(name, '/');
    if (slash)
        *slash = '\0';
    const ukd_type *t = ukd_filetypes_match(ft, name, kind);
    char *cmd = ukd_open_command(t, path);
    bool ok = true;
    if (print) {
        printf("%s\t%s\t%s\t%s\t%s%s\t%s\n", arg, t->name, t->label, t->icon,
               kind_word(kind), link ? "+link" : "", cmd ? cmd : "");
    } else if (!cmd) {
        fprintf(stderr, "%s: %s: nothing opens %s files\n", prog, arg,
                t->label);
        ok = false;
    } else if (uk_spawn_detached(cmd, NULL) < 0) {
        fprintf(stderr, "%s: %s: cannot run /bin/sh: %s\n", prog, arg,
                strerror(errno));
        ok = false;
    }
    free(cmd);
    free(path);
    return ok;
}

int main(int argc, char **argv)
{
    const char *types_path = NULL, *check = NULL;
    bool print = false;
    int i = 1;
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "--filetypes") && i + 1 < argc)
            types_path = argv[++i];
        else if (!strcmp(argv[i], "--type"))
            print = true;
        else if (!strcmp(argv[i], "--check") && i + 1 < argc)
            check = argv[++i];
        else if (!strcmp(argv[i], "--")) {
            i++;
            break;
        } else if (argv[i][0] == '-' && argv[i][1])
            return usage();
        else
            break;
    }

    if (check) {
        if (i < argc || types_path || print)
            return usage();
        ukd_filetypes *ft = ukd_filetypes_new();
        int errors = 0;
        bool ok = ft && ukd_filetypes_parse_file(ft, check, log_msg, &errors);
        if (!ok && errno == ENOENT)
            fprintf(stderr, "%s: %s: no such file\n", prog, check);
        if (ok)
            printf("%s: %u types\n", check, ukd_filetypes_count(ft));
        ukd_filetypes_free(ft);
        return ok ? 0 : 1;
    }
    if (i >= argc)
        return usage();

    ukd_filetypes *ft = ukd_filetypes_load(types_path,
                                           UKIYOE_INSTALLED_FILETYPES,
                                           log_msg, NULL);
    if (!ft) {
        fprintf(stderr, "%s: out of memory\n", prog);
        return 1;
    }
    int rc = 0;
    for (; i < argc; i++)
        if (!one(ft, argv[i], print))
            rc = 1;
    ukd_filetypes_free(ft);
    if (fflush(stdout) != 0)
        rc = 1;
    return rc;
}
