/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-19
 * SPDX-License-Identifier: MIT
 */
#define _POSIX_C_SOURCE 200112L
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *dir;
static int failures;
#define CHECK(expr) do { \
        if (!(expr)) { \
                fprintf(stderr, "exectest: %d: %s\n", __LINE__, #expr); \
                failures++; \
        } \
} while (0)

/* POSIX PATH search and text-file fallback preserve arguments and environment. */
static void
test_exec_scripts(void)
{
        char directory[512], script[512];
        FILE *stream;
        pid_t child;
        int status;
        char *arguments[] = { "ranlib", "with spaces", "", "kept", NULL };

        snprintf(directory, sizeof(directory), "%s/exec-fixture", dir);
        snprintf(script, sizeof(script), "%s/exec-fixture/script", dir);
        CHECK(mkdir(directory, 0755) == 0);
        stream = fopen(script, "w");
        CHECK(stream != NULL);
        if (!stream)
                return;
        fputs("if [ \"$#\" -eq 3 ] && [ \"$1\" = 'with spaces' ] && "
            "[ -z \"$2\" ] && [ \"$EXEC_CHECK\" = \"$3\" ]; then\n"
            "/bin/true || exit 99\nexit 37\nfi\n"
            "exit 99\n", stream);
        CHECK(fclose(stream) == 0);
        CHECK(chmod(script, 0755) == 0);
        for (int mode = 0; mode < 6; mode++) {
                child = fork();
                if (child == 0) {
                        setenv("EXEC_CHECK", "kept", 1);
                        setenv("PATH", directory, 1);
                        if (mode >= 2 && mode <= 4) {
                                if (chdir(directory) != 0)
                                        _exit(98);
                                setenv("PATH", mode == 2 ? ":/missing" :
                                    mode == 3 ? "/missing:" : "", 1);
                        }
                        if (mode == 5)
                                execlp("script", "ranlib", "with spaces", "",
                                    "kept", (char *)NULL);
                        else
                                execvp(mode == 0 ? script : "script", arguments);
                        _exit(97);
                }
                CHECK(child > 0 && waitpid(child, &status, 0) == child &&
                    WIFEXITED(status) && WEXITSTATUS(status) == 37);
        }
        errno = 0;
        char *environment[] = { NULL };
        CHECK(execve(script, arguments, environment) == -1 && errno == ENOEXEC);
        errno = 0;
        CHECK(execvp("", arguments) == -1 && errno == ENOENT);
        CHECK(unlink(script) == 0);
        CHECK(rmdir(directory) == 0);
}

/* Write a script of text and give it the mode. */
static void
write_script(const char *script, const char *text, mode_t mode)
{
        FILE *stream = fopen(script, "w");

        CHECK(stream != NULL);
        if (stream == NULL)
                return;
        fputs(text, stream);
        CHECK(fclose(stream) == 0 && chmod(script, mode) == 0);
}

/* What execve of script with three arguments prints, or its error. */
static const char *
script_output(const char *script)
{
        static char out[1024];
        char *arguments[] = { "dropped", "a b", "", "c", NULL };
        char *environment[] = { NULL };
        size_t n = 0;
        ssize_t got;
        pid_t child;
        int p[2], status;

        CHECK(pipe(p) == 0);
        if ((child = fork()) == 0) {
                dup2(p[1], 1);
                close(p[0]);
                close(p[1]);
                execve(script, arguments, environment);
                dprintf(1, "error %s", errno == ENOENT ? "ENOENT" :
                    errno == ENOEXEC ? "ENOEXEC" :
                    errno == EACCES ? "EACCES" : strerror(errno));
                _exit(0);
        }
        close(p[1]);
        while (n < sizeof(out) - 1 &&
            (got = read(p[0], out + n, sizeof(out) - 1 - n)) > 0)
                n += (size_t)got;
        out[n] = '\0';
        close(p[0]);
        CHECK(child > 0 && waitpid(child, &status, 0) == child &&
            WIFEXITED(status) && WEXITSTATUS(status) == 0);
        return out;
}

/* "#!" scripts, which the kernel gives to their interpreters. */
static void
test_interpreters(void)
{
        char script[512], other[512], text[1200], want[1200];

        snprintf(script, sizeof(script), "%s/exec-interp", dir);
        snprintf(other, sizeof(other), "%s/exec-other", dir);

        /* The argument, the script's path, then the caller's but the first. */
        snprintf(want, sizeof(want), "[%s][a b][][c]", script);
        write_script(script, "#!/usr/bin/printf [%s]\nnot read\n", 0755);
        CHECK(strcmp(script_output(script), want) == 0);
        write_script(script, "#! \t/usr/bin/printf \t [%s] \t\n", 0755);
        CHECK(strcmp(script_output(script), want) == 0);
        write_script(script, "#!/usr/bin/printf [%s]", 0755);
        CHECK(strcmp(script_output(script), want) == 0);
        /* One argument, with its blanks. */
        snprintf(want, sizeof(want), "<%s  a b><  c>", script);
        write_script(script, "#!/usr/bin/printf <%s  %s>\n", 0755);
        CHECK(strcmp(script_output(script), want) == 0);
        /* None. */
        snprintf(want, sizeof(want), "%s a b  c\n", script);
        write_script(script, "#!/bin/echo\n", 0755);
        CHECK(strcmp(script_output(script), want) == 0);

        write_script(script, "#!/nonexistent\n", 0755);
        CHECK(strcmp(script_output(script), "error ENOENT") == 0);
        write_script(script, "#! \n/bin/echo\n", 0755);
        CHECK(strcmp(script_output(script), "error ENOEXEC") == 0);
        write_script(script, "#!", 0755);
        CHECK(strcmp(script_output(script), "error ENOEXEC") == 0);
        write_script(script, "#!/usr\n", 0755);
        CHECK(strcmp(script_output(script), "error EACCES") == 0);
        /* The longest line, and one longer: 1024 bytes with the newline. */
        memset(text, 'x', sizeof(text));
        memcpy(text, "#!/bin/echo ", 12);
        strcpy(text + 1023, "\n");
        write_script(script, text, 0755);
        CHECK(strncmp(script_output(script), "xxxx", 4) == 0);
        strcpy(text + 1023, "x\n");
        write_script(script, text, 0755);
        CHECK(strcmp(script_output(script), "error ENOEXEC") == 0);
        /* An interpreter that is a script, or may not be executed. */
        snprintf(text, sizeof(text), "#!%s\n", other);
        write_script(script, text, 0755);
        write_script(other, "#!/bin/echo\n", 0755);
        CHECK(strcmp(script_output(script), "error ENOEXEC") == 0);
        CHECK(chmod(other, 0644) == 0);
        CHECK(strcmp(script_output(script), "error EACCES") == 0);
        CHECK(unlink(script) == 0 && unlink(other) == 0);
}

int
main(int argc, char **argv)
{
        /* As a script's interpreter, for utiltest: the ids it runs with. */
        if (argc >= 2 && strcmp(argv[1], "-ids") == 0) {
                printf("%d %d\n", (int)getuid(), (int)geteuid());
                return 0;
        }
        if (argc != 2)
                return 2;
        dir = argv[1];
        test_exec_scripts();
        test_interpreters();
        printf("exectest: %d failures\n", failures);
        return failures != 0;
}
