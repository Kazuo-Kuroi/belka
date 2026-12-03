/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CC_PATH "/usr/bin/cc"

static void
usage(void)
{
        fputs("usage: c99 [-cEgs] [-D name[=value]] [-I directory] "
            "[-L directory] [-O level] [-o outfile] [-U name] "
            "file ...\n", stderr);
        exit(EXIT_FAILURE);
}

static void *
allocate(size_t size)
{
        void *p = malloc(size);

        if (p == NULL) {
                perror("c99");
                exit(EXIT_FAILURE);
        }
        return p;
}

static char *
prepend(const char *prefix, const char *value)
{
        size_t left = strlen(prefix), right = strlen(value);
        char *arg = allocate(left + right + 1);

        memcpy(arg, prefix, left);
        memcpy(arg + left, value, right + 1);
        return arg;
}

int
main(int argc, char **argv)
{
        char **args, **undefs;
        size_t n = 2, nu = 0;
        int operands = 0, ended = 0;

        if ((size_t)argc > SIZE_MAX / sizeof(*args) - 3)
                return EXIT_FAILURE;
        args = allocate(((size_t)argc + 3) * sizeof(*args));
        undefs = allocate((size_t)argc * sizeof(*undefs));
        args[0] = CC_PATH;
        args[1] = "-std=c99";
        for (int i = 1; i < argc; i++) {
                char *arg = argv[i];
                const char *value;
                char option;

                if (!ended && strcmp(arg, "--") == 0) {
                        ended = 1;
                        continue;
                }
                if (ended || arg[0] != '-' || arg[1] == '\0') {
                        if (arg[0] == '-' || arg[0] == '@')
                                arg = prepend("./", arg);
                        args[n++] = arg;
                        operands++;
                        continue;
                }
                option = arg[1];
                if (strchr("cEgs", option) != NULL && arg[2] == '\0') {
                        args[n++] = arg;
                        continue;
                }
                if (strchr("DILOUlo", option) == NULL)
                        usage();
                if (arg[2] == '\0') {
                        if (++i == argc)
                                usage();
                        value = argv[i];
                        if (option == 'o') {
                                args[n++] = arg;
                                args[n++] = argv[i];
                                continue;
                        }
                        arg = prepend(arg, value);
                }
                /* On Belka, XSI networking functions live in libc. */
                if (strcmp(arg, "-lxnet") == 0)
                        arg = "-lc";
                if (option == 'U')
                        undefs[nu++] = arg;
                else
                        args[n++] = arg;
        }
        if (operands == 0)
                usage();
        /* Issue 6 gives every -U precedence over the -D options. */
        memcpy(args + n, undefs, nu * sizeof(*args));
        args[n + nu] = NULL;
        execv(CC_PATH, args);
        fprintf(stderr, "c99: %s: %s\n", CC_PATH, strerror(errno));
        return EXIT_FAILURE;
}
