/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/*
 * getopt optstring [argument ...]: the arguments rewritten for a shell
 * script to take apart, System V's command, as in
 *
 *      eval set -- "$(getopt ab:c "$@")"
 *
 * optstring names the options, each letter followed by a colon if it
 * takes an argument. The options found go first, each in a word of its
 * own and its argument in the next, then --, then the operands. An
 * argument may be attached (-bvalue) or the next word; letters without
 * arguments may be grouped (-ac). -- ends the options, and - alone is an
 * operand. Options may follow operands, unless optstring starts with +,
 * when the first operand ends them, as POSIX's getopts does.
 *
 * Every argument and operand is put in single quotes, so eval gives
 * back the words as they were, blanks and quotes in them included. An
 * unknown option, or one missing its argument, is reported and left
 * out; the rest is still written, and the status is 1. With no
 * optstring the status is 2.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int status;

/* A word, in single quotes; a quote in it as '\''. */
static void
quoted(const char *s)
{
        putchar(' ');
        putchar('\'');
        for (; *s != '\0'; s++) {
                if (*s == '\'')
                        fputs("'\\''", stdout);
                else
                        putchar(*s);
        }
        putchar('\'');
}

/* An option letter, quoted unless it is a letter or a digit. */
static void
option(int c)
{
        char s[3] = { '-', (char)c, '\0' };

        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9')) {
                putchar(' ');
                fputs(s, stdout);
        } else {
                quoted(s);
        }
}

int
main(int argc, char **argv)
{
        const char *opts;
        char **operands;
        int nops = 0, inorder, i;

        if (argc < 2) {
                fprintf(stderr, "usage: getopt optstring [argument ...]\n");
                return 2;
        }
        opts = argv[1];
        inorder = opts[0] == '+';
        if (inorder)
                opts++;
        if ((operands = calloc((size_t)argc, sizeof(*operands))) == NULL) {
                perror("getopt");
                return 2;
        }
        for (i = 2; i < argc; i++) {
                const char *a = argv[i];

                if (strcmp(a, "--") == 0) {
                        i++;
                        break;
                }
                if (a[0] != '-' || a[1] == '\0') {
                        if (inorder)
                                break;
                        operands[nops++] = argv[i];
                        continue;
                }
                for (const char *c = a + 1; *c != '\0'; c++) {
                        const char *o = *c == ':' ? NULL : strchr(opts, *c);

                        if (o == NULL) {
                                fprintf(stderr, "getopt: unknown option "
                                    "-- %c\n", *c);
                                status = 1;
                                continue;
                        }
                        if (o[1] != ':') {
                                option(*c);
                                continue;
                        }
                        if (c[1] != '\0') {
                                option(*c);
                                quoted(c + 1);
                        } else if (i + 1 < argc) {
                                option(*c);
                                quoted(argv[++i]);
                        } else {
                                fprintf(stderr, "getopt: option requires an "
                                    "argument -- %c\n", *c);
                                status = 1;
                        }
                        break;
                }
        }
        fputs(" --", stdout);
        for (int k = 0; k < nops; k++)
                quoted(operands[k]);
        for (; i < argc; i++)
                quoted(argv[i]);
        putchar('\n');
        free(operands);
        if (fflush(stdout) != 0 || ferror(stdout)) {
                perror("getopt: standard output");
                return 2;
        }
        return status;
}
