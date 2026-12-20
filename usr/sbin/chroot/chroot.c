/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-19
 * SPDX-License-Identifier: MIT
 */

/*
 * chroot newroot [command [argument ...]]: run command, found by PATH
 * under newroot, with newroot as its root directory (chroot(2)) and its
 * current directory, for the superuser. With no command, the shell in
 * SHELL, or /bin/sh, runs interactively. The exit status is the
 * command's, or 125 if chroot fails, 126 if the command cannot run, 127
 * if it is not found.
 */

#define _DEFAULT_SOURCE

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
        const char *shell;

        if (argc < 2) {
                fprintf(stderr, "usage: chroot newroot [command "
                    "[argument ...]]\n");
                return 125;
        }
        if (chdir(argv[1]) != 0 || chroot(".") != 0) {
                fprintf(stderr, "chroot: %s: %s\n", argv[1], strerror(errno));
                return 125;
        }
        if (argc == 2) {
                if ((shell = getenv("SHELL")) == NULL || *shell == '\0')
                        shell = "/bin/sh";
                execl(shell, shell, "-i", (char *)NULL);
                fprintf(stderr, "chroot: %s: %s\n", shell, strerror(errno));
                return errno == ENOENT ? 127 : 126;
        }
        execvp(argv[2], argv + 2);
        fprintf(stderr, "chroot: %s: %s\n", argv[2], strerror(errno));
        return errno == ENOENT ? 127 : 126;
}
