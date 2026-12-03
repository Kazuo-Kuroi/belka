/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

#include <err.h>
#include <fcntl.h>
#include <locale.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <utmpx.h>
#include <wchar.h>
#include <wctype.h>

#define LINE_SIZE (sizeof(((struct utmpx *)0)->ut_line))

static volatile sig_atomic_t interrupted;

static void
interrupt(int signo)
{
        (void)signo;
        interrupted = 1;
}

static const char *
line_name(const char *name)
{
        return strncmp(name, "/dev/", 5) == 0 ? name + 5 : name;
}

static bool
valid_line(const char *line)
{
        if (strncmp(line, "pts/", 4) == 0) {
                line += 4;
                return *line != '\0' &&
                    line[strspn(line, "0123456789")] == '\0';
        }
        return *line != '\0' && line[strspn(line,
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")] ==
            '\0';
}

static int
recipient(const char *user, const char *wanted, const char *sender,
    char selected[LINE_SIZE + 1], unsigned *sessions)
{
        struct utmpx *entry;
        struct stat status;
        struct passwd *pw = getpwnam(user);
        int best = -1;
        time_t latest = 0;
        uid_t uid;

        if (pw == NULL)
                errx(1, "%s: unknown user", user);
        uid = pw->pw_uid;

        setutxent();
        while ((entry = getutxent()) != NULL) {
                char line[LINE_SIZE + 1], path[sizeof(line) + 5];
                int fd;

                if (entry->ut_type != USER_PROCESS ||
                    strlen(user) > sizeof(entry->ut_user) ||
                    strncmp(user, entry->ut_user, sizeof(entry->ut_user)) != 0)
                        continue;
                memcpy(line, entry->ut_line, LINE_SIZE);
                line[LINE_SIZE] = '\0';
                if (!valid_line(line) ||
                    (wanted != NULL && strcmp(line, wanted) != 0))
                        continue;
                ++*sessions;
                snprintf(path, sizeof(path), "/dev/%s", line);
                fd = open(path, O_WRONLY | O_NONBLOCK | O_NOCTTY | O_NOFOLLOW);
                if (fd < 0)
                        continue;
                if (fstat(fd, &status) < 0 || !isatty(fd) ||
                    status.st_uid != uid ||
                    (getuid() != 0 && !(status.st_mode & S_IWOTH)) ||
                    (best >= 0 && (strcmp(line, sender) == 0 ||
                    (strcmp(selected, sender) != 0 && status.st_atime <= latest)))) {
                        close(fd);
                        continue;
                }
                if (best >= 0)
                        close(best);
                best = fd;
                latest = status.st_atime;
                strcpy(selected, line);
        }
        endutxent();
        return best;
}

int
main(int argc, char **argv)
{
        struct sigaction action = { .sa_handler = interrupt };
        const struct passwd *pw;
        const char *device, *terminal, *wanted = NULL;
        char selected[LINE_SIZE + 1];
        char when[128] = "unknown time";
        FILE *out;
        time_t now;
        int fd, alert_fd, i = 1, result = 0;
        unsigned sessions = 0;
        wint_t ch;
        bool newline = true;

        if (i < argc && strcmp(argv[i], "--") == 0)
                ++i;
        if (argc - i < 1 || argc - i > 2 || argv[i][0] == '-')
                errx(1, "usage: write user [terminal]");
        if (argc - i == 2)
                wanted = line_name(argv[i + 1]);

        setlocale(LC_ALL, "");
        device = ttyname(STDIN_FILENO);
        if (device == NULL)
                device = ttyname(STDOUT_FILENO);
        if (device == NULL)
                device = ttyname(STDERR_FILENO);
        if (device == NULL)
                errx(1, "no terminal");
        terminal = line_name(device);
        fd = recipient(argv[i], wanted, terminal, selected, &sessions);
        if (fd < 0)
                errx(1, "%s: no terminal accepting messages", argv[i]);
        pw = getpwuid(getuid());
        if (pw == NULL)
                errx(1, "cannot determine sender");
        out = fdopen(fd, "w");
        if (out == NULL)
                err(1, "fdopen");

        sigemptyset(&action.sa_mask);
        if (sigaction(SIGINT, &action, NULL) < 0)
                err(1, "sigaction");
        now = time(NULL);
        if (now != (time_t)-1) {
                struct tm *local = localtime(&now);
                if (local != NULL)
                        strftime(when, sizeof(when), "%c", local);
        }
        if (wanted == NULL && sessions > 1 &&
            (printf("Writing to %s on %s\n", argv[i], selected) < 0 ||
            fflush(stdout) == EOF))
                err(1, "stdout");
        alert_fd = open(device, O_WRONLY | O_NONBLOCK | O_NOCTTY);
        if (alert_fd >= 0) {
                (void)write(alert_fd, "\a\a", 2);
                close(alert_fd);
        }
        if (fwprintf(out, L"\nMessage from %s (%s) [%s]...\n",
            pw->pw_name, terminal, when) < 0 || fflush(out) == EOF)
                err(1, "%s", selected);

        while (!interrupted && (ch = fgetwc(stdin)) != WEOF) {
                if (iswprint(ch) || iswspace(ch) || ch == L'\a') {
                        if (fputwc(ch, out) == WEOF)
                                err(1, "%s", selected);
                } else if (fwprintf(out, L"\\x%02lx", (unsigned long)ch) < 0) {
                        err(1, "%s", selected);
                }
                newline = ch == L'\n';
                if (newline && fflush(out) == EOF)
                        err(1, "%s", selected);
        }
        if (!interrupted && ferror(stdin)) {
                warn("stdin");
                result = 1;
        }
        if ((!newline && fputwc(L'\n', out) == WEOF) ||
            fputws(L"EOT\n", out) < 0 || fclose(out) == EOF)
                err(1, "%s", selected);
        return result;
}
