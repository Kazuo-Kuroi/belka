/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-21
 * SPDX-License-Identifier: MIT
 */

/*
 * The boot partition: the EFI system partition, which /etc/vfstab names
 * at /stand/efi, not mounted at boot. The kernel fileset's files are in
 * /stand, on the root; the boot loader, Limine, reads FAT only, so what
 * it starts is a copy here:
 *
 *   EFI/BOOT/BOOTX64.EFI        the loader
 *   boot/limine/limine.conf     its menu
 *   boot/belka, boot/belka-N    kernels, N the release's build
 *
 * A new kernel is written under its own name, and then the menu is
 * replaced by one that starts it, with "upgrade=N" among its arguments,
 * by which the booted system knows that it is the one a staged change
 * waits for. The entry it replaces becomes the "previous kernel".
 */

#define _DEFAULT_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "sysinstall.h"

#define VFSTAB          "/etc/vfstab"
#define EFI             "/stand/efi"
#define MENU            EFI "/boot/limine/limine.conf"
#define SAVED           STAGING "/limine.conf"
#define KERNELS         "boot():/boot/belka"
#define OLD_TITLE       "/Belka (previous kernel)"
#define MENU_MAX        65536

#define SYS_systeminfo  139
#define SI_BOOTARGS     0x10001

static int mounted;

/* What the boot loader passed the kernel; mlibc has no call for it. */
static void
boot_arguments(char *buf, size_t len)
{
        long ret;
        unsigned char failed;

        __asm__ volatile("syscall; setc %1"
            : "=a"(ret), "=r"(failed)
            : "a"((long)SYS_systeminfo), "D"((long)SI_BOOTARGS), "S"(buf),
            "d"(len)
            : "rcx", "r11", "memory", "cc");
        if (failed)
                buf[0] = '\0';
}

/* Whether the kernel running is the one that build's change put there. */
int
boot_running(uint64_t build)
{
        char args[512], word[40], *line = args, *w;

        boot_arguments(args, sizeof(args));
        snprintf(word, sizeof(word), "upgrade=%ju", (uintmax_t)build);
        while ((w = next_word(&line)) != NULL)
                if (strcmp(w, word) == 0)
                        return 1;
        return 0;
}

int
boot_present(void)
{
        char *text = read_file(VFSTAB, 65536, NULL), *line, *next, *w;
        int i, found = 0;

        for (line = text; line != NULL && !found; line = next) {
                if ((next = strchr(line, '\n')) != NULL)
                        *next++ = '\0';
                if (line[0] == '#')
                        continue;
                w = strtok(line, " \t");
                for (i = 0; i < 2 && w != NULL; i++)
                        w = strtok(NULL, " \t");
                found = w != NULL && strcmp(w, EFI) == 0;
        }
        free(text);
        return found;
}

static int
run(const char *prog, const char *arg)
{
        int status;
        pid_t pid;

        fflush(NULL);
        if ((pid = fork()) == -1)
                die("fork: %s", strerror(errno));
        if (pid == 0) {
                execl(prog, prog, arg, (char *)NULL);
                _exit(127);
        }
        while (waitpid(pid, &status, 0) == -1)
                if (errno != EINTR)
                        die("wait: %s", strerror(errno));
        return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void
boot_umount(void)
{
        if (mounted) {
                mounted = 0;
                if (!run("/sbin/umount", EFI))
                        warn_("%s is still mounted", EFI);
        }
}

static void
boot_mount(void)
{
        struct stat st, up;

        if (mkdir(EFI, 0755) == -1 && errno != EEXIST)
                die("%s: %s", EFI, strerror(errno));
        if (stat(EFI, &st) == -1 || stat("/stand", &up) == -1)
                die("%s: %s", EFI, strerror(errno));
        if (st.st_dev != up.st_dev)
                return;                 /* mounted already */
        if (!run("/sbin/mount", EFI))
                die("%s: not mounted", EFI);
        mounted = 1;
        /* die() leaves by exit. */
        atexit(boot_umount);
}

/* Whether the menu text names the kernel file boot/name. */
static int
names(const char *menu, const char *name)
{
        size_t n = strlen(name);
        const char *p;

        for (p = menu; (p = strstr(p, "/boot/")) != NULL; p += 6)
                if (strncmp(p + 6, name, n) == 0 && (p[6 + n] == '\0' ||
                    isspace((unsigned char)p[6 + n])))
                        return 1;
        return 0;
}

/* Remove kernels no menu entry starts. */
static void
sweep(const char *menu)
{
        struct dirent *de;
        char *path;
        DIR *d;

        if ((d = opendir(EFI "/boot")) == NULL)
                die("%s/boot: %s", EFI, strerror(errno));
        while ((de = readdir(d)) != NULL)
                if ((strncmp(de->d_name, "belka-", 6) == 0 ||
                    strcmp(de->d_name, "belka") == 0) &&
                    !names(menu, de->d_name)) {
                        path = path_of(EFI "/boot", de->d_name);
                        (void)unlink(path);
                        free(path);
                }
        closedir(d);
}

/* The value of a "key: value" line, or NULL. */
static const char *
value(const char *line, const char *key)
{
        size_t n = strlen(key);

        line += strspn(line, " \t");
        if (strncasecmp(line, key, n) != 0)
                return NULL;
        line += n + strspn(line + n, " \t");
        if (*line++ != ':')
                return NULL;
        return line + strspn(line, " \t");
}

/* The arguments, but for an earlier "upgrade=". */
static void
put_arguments(FILE *f, const char *args, uint64_t build)
{
        char *copy = xstrdup(args), *line = copy, *w;

        fprintf(f, "    cmdline:");
        while ((w = next_word(&line)) != NULL)
                if (*w != '\0' && strncmp(w, "upgrade=", 8) != 0)
                        fprintf(f, " %s", w);
        fprintf(f, " upgrade=%ju\n", (uintmax_t)build);
        free(copy);
}

/*
 * The menu with the new kernel in the entry that starts Belka, and that
 * entry as it was after it. An entry is a line that starts with "/" and
 * those after it, up to the next.
 */
static char *
new_menu(const char *menu, uint64_t build)
{
        char *copy = xstrdup(menu), *line[4096], *p, *out, *w;
        int entry[4096], n = 0, i, j, end, nentries = 0, ours = -1, args;
        size_t len;
        FILE *f;

        for (p = copy; p != NULL && *p != '\0'; n++) {
                if (n == 4096)
                        die("%s: too long", MENU);
                line[n] = p;
                if ((p = strchr(p, '\n')) != NULL)
                        *p++ = '\0';
                w = line[n] + strspn(line[n], " \t");
                if (*w == '/')
                        nentries++;
                entry[n] = nentries;
                if (ours == -1 && nentries > 0 &&
                    (w = (char *)value(line[n], "path")) != NULL &&
                    strncmp(w, KERNELS, sizeof(KERNELS) - 1) == 0)
                        ours = nentries;
        }
        if (ours == -1)
                die("%s: no entry starts Belka (path: %s)", MENU, KERNELS);
        if ((f = open_memstream(&out, &len)) == NULL)
                die("out of memory");
        for (i = 0; i < n; i = end) {
                for (end = i + 1; end < n && entry[end] == entry[i]; end++)
                        continue;
                if (entry[i] > 0 && entry[i] != ours &&
                    strcmp(line[i] + strspn(line[i], " \t"), OLD_TITLE) == 0)
                        continue;
                if (entry[i] != ours) {
                        for (j = i; j < end; j++)
                                fprintf(f, "%s\n", line[j]);
                        continue;
                }
                args = 0;
                fprintf(f, "%s\n", line[i]);
                for (j = i + 1; j < end; j++)
                        if (value(line[j], "path") != NULL)
                                fprintf(f, "    path: %s-%ju\n", KERNELS,
                                    (uintmax_t)build);
                        else if (value(line[j], "cmdline") != NULL) {
                                put_arguments(f, value(line[j], "cmdline"),
                                    build);
                                args = 1;
                        } else if (line[j][strspn(line[j], " \t")] != '\0')
                                fprintf(f, "%s\n", line[j]);
                if (!args)
                        put_arguments(f, "", build);
                fprintf(f, "\n%s\n", OLD_TITLE);
                for (j = i + 1; j < end; j++)
                        if (line[j][strspn(line[j], " \t")] != '\0')
                                fprintf(f, "%s\n", line[j]);
                if (end < n)
                        fprintf(f, "\n");
        }
        if (fclose(f) != 0)
                die("out of memory");
        free(copy);
        return out;
}

/*
 * Put a kernel, and the loader if it is not NULL, on the boot partition,
 * and have the kernel started from the next boot on. The menu as it was
 * is kept in SAVED.
 */
void
boot_stage(const char *kernel, const char *loader, uint64_t build)
{
        static const char efi[] = EFI "/EFI/BOOT/BOOTX64.EFI";
        char *menu, *new, path[128], tmp[136];
        size_t len;

        boot_mount();
        if ((menu = read_file(MENU, MENU_MAX, &len)) == NULL)
                die("%s: %s", MENU, strerror(errno));
        new = new_menu(menu, build);
        write_file(SAVED, menu, len);
        sweep(menu);
        snprintf(path, sizeof(path), "%s/boot/belka-%ju", EFI,
            (uintmax_t)build);
        snprintf(tmp, sizeof(tmp), "%s.tmp", path);
        if (copy_file(kernel, tmp, 0644) == -1 || rename(tmp, path) == -1)
                die("%s: %s", path, strerror(errno));
        if (loader != NULL && (copy_file(loader, EFI "/EFI/BOOT/NEW.EFI",
            0644) == -1 || rename(EFI "/EFI/BOOT/NEW.EFI", efi) == -1))
                die("%s: %s", efi, strerror(errno));
        write_file(MENU, new, strlen(new));
        free(menu);
        free(new);
        boot_umount();
}

/* The menu as it was before boot_stage. */
void
boot_cancel(void)
{
        char *menu;
        size_t len;

        if ((menu = read_file(SAVED, MENU_MAX, &len)) == NULL) {
                if (errno == ENOENT)
                        return;
                die("%s: %s", SAVED, strerror(errno));
        }
        boot_mount();
        write_file(MENU, menu, len);
        sweep(menu);
        free(menu);
        boot_umount();
        (void)unlink(SAVED);
}
