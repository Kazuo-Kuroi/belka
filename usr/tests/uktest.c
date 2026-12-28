/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-16
 * SPDX-License-Identifier: MIT
 */

/*
 * uktest: Ukiyo-e's server on Belka, through its Belka backend, on
 * skld's made-up GPU (skld -S -F), with a FIFO of evdev records for its
 * keyboard:
 *
 *   - without $XDG_RUNTIME_DIR, the server listens in /tmp/ukiyoe-UID,
 *     a folder of root's own, mode 0700;
 *   - ukiyoe-hello connects there, draws and presents 30 frames, each
 *     paced by the server, which the driver's presents pace, and ends;
 *   - ukiyoe-gallery, the C++ binding's example on the shared C++
 *     runtime, when the image has it, opens its window, sets a slider
 *     and ends (--selftest);
 *   - ukiyoe-term opens its window and runs a program on a pty, which
 *     finds its terminal a /dev/pts slave, and ends with it;
 *   - a program the server starts (--exec) is reaped when it exits, its
 *     process descriptor saying so, and its status logged;
 *   - a second server cannot have the display (the driver's one client);
 *   - Ctrl+Alt+Backspace on the keyboard ends the server, cleanly, and
 *     its last desktop (--dump) is the display's size and not blank.
 *
 * It prints only "uktest: N failures".
 */

#define _DEFAULT_SOURCE

#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../../sys/sys/input.h"

#define DSP             "/tmp/ukt.dsp"
#define KBD             "/tmp/ukt.kbd"
#define LOG             "/tmp/ukt.log"
#define DUMP            "/tmp/ukt.ppm"
#define TTYOUT          "/tmp/ukt.tty"
#define DIR             "/tmp/ukiyoe-0"
#define SOCK            DIR "/ukiyoe-0"

static int failures;

#define CHECK(c) do {                                                   \
                if (!(c)) {                                             \
                        fprintf(stderr, "uktest: %d: %s\n", __LINE__, #c); \
                        failures++;                                     \
                }                                                       \
        } while (0)

static void
pause_ms(unsigned int ms)
{
        struct timespec ts = { (time_t)(ms / 1000),
            (long)(ms % 1000) * 1000000 };

        nanosleep(&ts, NULL);
}

/* argv run with stdout and stderr to log (or /dev/null): its pid. */
static pid_t
start(char *const argv[], const char *log)
{
        pid_t pid = fork();
        int fd;

        if (pid != 0)
                return pid;
        fd = open(log != NULL ? log : "/dev/null",
            O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (fd >= 0) {
                dup2(fd, 1);
                dup2(fd, 2);
                close(fd);
        }
        execv(argv[0], argv);
        _exit(127);
}

/* pid's exit status, waiting up to ms; -1 if it has not ended. */
static int
reap(pid_t pid, unsigned int ms)
{
        int st;

        for (unsigned int t = 0; t <= ms; t += 50) {
                if (waitpid(pid, &st, WNOHANG) == pid)
                        return WIFEXITED(st) ? WEXITSTATUS(st) :
                            128 + WTERMSIG(st);
                pause_ms(50);
        }
        return -1;
}

static void
stop(pid_t pid)
{
        if (pid <= 0)
                return;
        kill(pid, SIGTERM);
        if (reap(pid, 5000) < 0) {
                kill(pid, SIGKILL);
                (void)reap(pid, 5000);
        }
}

static int
appears(const char *path, unsigned int ms)
{
        struct stat sb;

        for (unsigned int t = 0; t <= ms; t += 50) {
                if (stat(path, &sb) == 0)
                        return 1;
                pause_ms(50);
        }
        return 0;
}

/* Whether the log has a line with what in it, waiting up to ms. */
static int
logged(const char *what, unsigned int ms)
{
        char line[256];

        for (unsigned int t = 0; t <= ms; t += 50) {
                FILE *f = fopen(LOG, "r");
                int found = 0;

                while (f != NULL && !found &&
                    fgets(line, sizeof(line), f) != NULL)
                        found = strstr(line, what) != NULL;
                if (f != NULL)
                        fclose(f);
                if (found)
                        return 1;
                pause_ms(50);
        }
        return 0;
}

static void
key(int fd, unsigned int code, int value)
{
        struct input_event e[2];

        memset(e, 0, sizeof(e));
        e[0].type = EV_KEY;
        e[0].code = (uint16_t)code;
        e[0].value = value;
        e[1].type = EV_SYN;
        e[1].code = SYN_REPORT;
        (void)write(fd, e, sizeof(e));
}

/* The dump: P6, its size, and whether it has more than one colour. */
static int
check_dump(int *w, int *h, int *colours)
{
        FILE *f = fopen(DUMP, "rb");
        unsigned char first[3], px[3];
        int max;

        *w = *h = *colours = 0;
        if (f == NULL)
                return -1;
        if (fscanf(f, "P6 %d %d %d", w, h, &max) != 3 || fgetc(f) != '\n' ||
            fread(first, 1, 3, f) != 3) {
                fclose(f);
                return -1;
        }
        *colours = 1;
        while (fread(px, 1, 3, f) == 3)
                if (memcmp(px, first, 3) != 0) {
                        *colours = 2;
                        break;
                }
        fclose(f);
        return 0;
}

int
main(void)
{
        char *skld[] = { "/usr/sbin/skld", "-S", "-F", "-p", DSP, NULL };
        char *server[] = { "/usr/bin/ukiyoe", "--backend", "belka",
            "--dump", DUMP, "--exec", "exit 3", NULL };
        char *second[] = { "/usr/bin/ukiyoe", "--backend", "belka",
            "--display", "/tmp/ukt2.sock", NULL };
        char *hello[] = { "/usr/bin/ukiyoe-hello", "--animate", "--frames",
            "30", NULL };
        char *gallery[] = { "/usr/bin/ukiyoe-gallery", "--selftest", NULL };
        char *term[] = { "/usr/bin/ukiyoe-term", "-e", "/bin/sh", "-c",
            "tty > " TTYOUT, NULL };
        char ttyname_[64] = "";
        FILE *tf;
        struct stat sb;
        pid_t drv, srv = -1, two, cli;
        int kbd = -1, r, w, h, colours;

        signal(SIGPIPE, SIG_IGN);
        unlink(DSP);
        unlink(KBD);
        unlink(LOG);
        unlink(DUMP);
        unlink(TTYOUT);
        unlink(SOCK);
        rmdir(DIR);
        unsetenv("XDG_RUNTIME_DIR");
        unsetenv("UKIYOE_DISPLAY");
        unsetenv("DSP_FD");
        setenv("DSP_SOCKET", DSP, 1);
        setenv("UKIYOE_EVDEV", KBD, 1);
        CHECK(mkfifo(KBD, 0600) == 0);

        drv = start(skld, NULL);
        CHECK(drv > 0 && appears(DSP, 5000));
        srv = start(server, LOG);
        CHECK(srv > 0 && appears(SOCK, 10000));
        CHECK(lstat(DIR, &sb) == 0 && S_ISDIR(sb.st_mode) &&
            sb.st_uid == 0 && (sb.st_mode & 0777) == 0700);

        CHECK(logged("'exit 3' exited with status 3", 5000));

        cli = start(hello, LOG);
        CHECK(cli > 0 && (r = reap(cli, 30000)) == 0);
        if (cli > 0 && r < 0)
                stop(cli);
        if (stat(gallery[0], &sb) == 0) {
                cli = start(gallery, LOG);
                CHECK(cli > 0 && (r = reap(cli, 30000)) == 0);
                if (cli > 0 && r < 0)
                        stop(cli);
                CHECK(logged("ukiyoe-gallery: selftest ok", 0));
        }

        cli = start(term, LOG);
        CHECK(cli > 0 && (r = reap(cli, 30000)) == 0);
        if (cli > 0 && r < 0)
                stop(cli);
        if ((tf = fopen(TTYOUT, "r")) != NULL) {
                if (fgets(ttyname_, sizeof(ttyname_), tf) == NULL)
                        ttyname_[0] = '\0';
                fclose(tf);
        }
        CHECK(strncmp(ttyname_, "/dev/pts/", 9) == 0);

        /* The display is the first server's: a second (on a socket of
         * its own) is refused it. */
        unsetenv("UKIYOE_EVDEV");
        two = start(second, LOG);
        CHECK(two > 0 && (r = reap(two, 10000)) == 1);
        if (two > 0 && r < 0)
                stop(two);
        CHECK(reap(srv, 0) < 0);        /* the first still runs */

        kbd = open(KBD, O_WRONLY | O_NONBLOCK);
        CHECK(kbd >= 0);
        if (kbd >= 0) {
                key(kbd, KEY_LEFTCTRL, 1);
                key(kbd, KEY_LEFTALT, 1);
                key(kbd, KEY_BACKSPACE, 1);
                CHECK(reap(srv, 10000) == 0);
                close(kbd);
        }
        if (reap(srv, 0) < 0)
                stop(srv);
        CHECK(check_dump(&w, &h, &colours) == 0 && w >= 640 && h >= 480 &&
            colours == 2);
        stop(drv);

        if (failures != 0) {
                FILE *f = fopen(LOG, "r");
                char line[256];

                while (f != NULL && fgets(line, sizeof(line), f) != NULL)
                        fprintf(stderr, "uktest: log: %s", line);
                if (f != NULL)
                        fclose(f);
        }
        unlink(KBD);
        unlink(DUMP);
        unlink("/tmp/ukt2.sock");
        printf("uktest: %d failures\n", failures);
        return failures != 0;
}
