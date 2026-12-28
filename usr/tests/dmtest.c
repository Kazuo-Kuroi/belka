/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-16
 * SPDX-License-Identifier: MIT
 */

/*
 * dmtest: ukdm(8) against skld's made-up GPU (skld -S -F), typed at
 * through a FIFO of evdev records (ukdm -i). As root, on the test image
 * (whose user "test" has the password "belka-test"):
 *
 *   - a wrong password is refused, and logged;
 *   - the right one starts the session, ~/.session, a script that runs
 *     this program again (as "dmtest session"), which checks that it
 *     runs as the user, in their home, with the display handed to it
 *     (DSP_FD: descriptor 3, no other open), and draws and presents a
 *     buffer on it;
 *   - while it runs, another connection to the driver is refused;
 *   - when it ends, the login shows again;
 *   - a second login's session is Ukiyo-e's server, which takes the
 *     display, runs ukiyoe-hello's frames, reads the keyboard after ukdm
 *     and ends with Ctrl+Alt+Backspace, the login back after it, which
 *     refuses an unknown user;
 *   - SIGTERM ends ukdm, and the driver, whose socket goes.
 *
 * It prints only "dmtest: N failures".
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

#include "../lib/libdisplay/display.h"
#include "../../sys/sys/input.h"

#define CONF            "/tmp/dmt.conf"
#define SOCK            "/tmp/dmt.sock"
#define KBD             "/tmp/dmt.kbd"
#define LOG             "/tmp/dmt.log"
#define RESULT          "/tmp/dmt.result"
#define GO              "/tmp/dmt.go"
#define USESSION        "/usr/people/test/.session"
#define HELLO           "/tmp/dmt.hello"

static int failures;

#define CHECK(c) do {                                                   \
                if (!(c)) {                                             \
                        fprintf(stderr, "dmtest: %d: %s\n", __LINE__, #c); \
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

/* --- The session, as the user. --- */

static int
session(void)
{
        char cwd[256], line[256];
        const char *home = getenv("HOME"), *fd = getenv(DSP_FD_ENV);
        struct dsp_state st;
        struct dsp_event ev;
        struct dsp_buf b;
        struct dsp *d;
        int ok = 1, shown = 0, step = 0;
        FILE *f;

        ok &= getuid() == 100 && geteuid() == 100 && getgid() == 100;
        ok &= home != NULL && strcmp(home, "/usr/people/test") == 0;
        ok &= getcwd(cwd, sizeof(cwd)) != NULL && strcmp(cwd, home) == 0;
        ok &= fd != NULL && strcmp(fd, "3") == 0;
        ok &= fcntl(3, F_GETFD) == 0 && fcntl(4, F_GETFD) == -1;
        ok &= getsid(0) == getpid();
        d = dsp_open(NULL);
        ok &= d != NULL && strcmp(dsp_driver(d), "skld") == 0;
        /* step: how far it got, for the result line. */
        if (d != NULL && (step = 1, dsp_state(d, &st) == 0) &&
            (step = 2, st.live == 0) && (step = 3,
            dsp_create(d, st.width, st.height, &b) == 0)) {
                step = 4;
                for (uint32_t i = 0; i < b.size / 4; i++)
                        b.pixels[i] = 0x00336699;
                if (dsp_present(d, &b, NULL, 0) == 0 && (step = 5))
                        for (int i = 0; i < 100 && !shown; i++) {
                                if (dsp_event(d, &ev, 0) > 0 &&
                                    ev.type == DSP_EV_PRESENTED)
                                        shown = 1;
                                else
                                        pause_ms(10);
                        }
        }
        ok &= shown;
        snprintf(line, sizeof(line),
            "%s uid %d home %s fd %s shown %d step %d errno %d\n",
            ok ? "ok" : "bad", (int)getuid(), home ? home : "-",
            fd ? fd : "-", shown, step, errno);
        if ((f = fopen(RESULT, "w")) != NULL) {
                fputs(line, f);
                fclose(f);
        }
        for (int i = 0; i < 500 && access(GO, F_OK) != 0; i++)
                pause_ms(10);
        return ok ? 0 : 1;
}

/* --- Typing. --- */

static int kbd = -1;

static void
key(unsigned int code, int value)
{
        struct input_event ev[2];

        memset(ev, 0, sizeof(ev));
        ev[0].type = EV_KEY;
        ev[0].code = (uint16_t)code;
        ev[0].value = value;
        ev[1].type = EV_SYN;
        ev[1].code = SYN_REPORT;
        for (int i = 0; i < 100; i++) {
                if (write(kbd, ev, sizeof(ev)) == (ssize_t)sizeof(ev))
                        return;
                pause_ms(50);           /* no reader yet: ukdm to come */
        }
        failures++;
        fprintf(stderr, "dmtest: no one reads the keyboard\n");
}

static unsigned int
code_of(char c)
{
        static const char *const rows[] = { "qwertyuiop", "asdfghjkl",
            "zxcvbnm" };
        static const unsigned int first[] = { KEY_Q, KEY_A, KEY_Z };
        const char *p;

        for (int r = 0; r < 3; r++)
                if ((p = strchr(rows[r], c)) != NULL)
                        return first[r] + (unsigned int)(p - rows[r]);
        if (c >= '1' && c <= '9')
                return KEY_1 + (unsigned int)(c - '1');
        if (c == '0')
                return KEY_0;
        return KEY_MINUS;
}

static void
type(const char *s)
{
        for (; *s != '\0'; s++) {
                unsigned int k = *s == '\t' ? KEY_TAB : *s == '\n' ?
                    KEY_ENTER : code_of(*s);

                key(k, 1);
                key(k, 0);
        }
}

/* Whether the log comes to have s in it within ms. */
static int
logged(const char *s, unsigned int ms)
{
        char buf[8192];

        for (unsigned int t = 0; t <= ms; t += 50) {
                int fd = open(LOG, O_RDONLY);
                ssize_t n = fd >= 0 ? read(fd, buf, sizeof(buf) - 1) : -1;

                if (fd >= 0)
                        close(fd);
                if (n > 0) {
                        buf[n] = '\0';
                        if (strstr(buf, s) != NULL)
                                return 1;
                }
                pause_ms(50);
        }
        return 0;
}

/* How many times s is in the log. */
static int
times_logged(const char *s)
{
        char buf[16384];
        int fd = open(LOG, O_RDONLY), n = 0;
        ssize_t len = fd >= 0 ? read(fd, buf, sizeof(buf) - 1) : -1;

        if (fd >= 0)
                close(fd);
        if (len <= 0)
                return 0;
        buf[len] = '\0';
        for (const char *p = buf; (p = strstr(p, s)) != NULL; p++)
                n++;
        return n;
}

/*
 * A second login, whose session is Ukiyo-e's server: it takes the
 * display it is handed, starts ukiyoe-hello, whose frames it presents,
 * reads the keyboard after ukdm (the FIFO, as $UKIYOE_EVDEV), which this
 * gives the user, and ends with Ctrl+Alt+Backspace; then the greeter is
 * back.
 */
static void
ukiyoe_session(void)
{
        FILE *f;
        struct stat sb;

        unlink(HELLO);
        if ((f = fopen(USESSION, "w")) != NULL) {
                fprintf(f, "#!/bin/sh\nUKIYOE_EVDEV=%s exec /usr/bin/ukiyoe "
                    "--exec 'ukiyoe-hello --animate --frames 20 && "
                    "touch %s'\n", KBD, HELLO);
                fclose(f);
        }
        /*
         * ukdm hands over only the system's input devices, not those -i
         * names (a test's), so the keyboard is given to the user here.
         */
        CHECK(chown(KBD, 100, 100) == 0);
        type("test\tbelka-test\n");
        CHECK(logged("login: test", 5000));
        for (int i = 0; i < 400 && access(HELLO, F_OK) != 0; i++)
                pause_ms(50);
        CHECK(access(HELLO, F_OK) == 0);
        key(KEY_LEFTCTRL, 1);
        key(KEY_LEFTALT, 1);
        key(KEY_BACKSPACE, 1);
        for (int i = 0; i < 200 &&
            times_logged("session for test ended (status 0)") < 2; i++)
                pause_ms(50);
        CHECK(times_logged("session for test ended (status 0)") == 2);
        CHECK(chown(KBD, 0, 0) == 0 && stat(KBD, &sb) == 0);
        key(KEY_BACKSPACE, 0);
        key(KEY_LEFTALT, 0);
        key(KEY_LEFTCTRL, 0);
        unlink(HELLO);
}

int
main(int argc, char **argv)
{
        struct stat sb;
        char res[256] = "";
        pid_t pid;
        int status = -1, fd;
        FILE *f;

        if (argc == 2 && strcmp(argv[1], "session") == 0)
                return session();
        signal(SIGPIPE, SIG_IGN);
        unlink(KBD);
        unlink(RESULT);
        unlink(GO);
        unlink(LOG);
        unlink(USESSION);
        if ((f = fopen(CONF, "w")) != NULL) {
                fprintf(f, "# dmtest's\ndriver = /usr/sbin/skld -S -F\n"
                    "socket = %s\nsession = exit 3\n",
                    SOCK);
                fclose(f);
        }
        /* A script, as users write it; it comes before the configuration's. */
        if ((f = fopen(USESSION, "w")) != NULL) {
                fprintf(f, "#!/bin/sh\nexec /usr/tests/dmtest session\n");
                fclose(f);
        }
        CHECK(chown(USESSION, 100, 100) == 0 && chmod(USESSION, 0755) == 0);
        CHECK(mkfifo(KBD, 0600) == 0);
        if ((pid = fork()) == 0) {
                if ((fd = open(LOG, O_WRONLY | O_CREAT | O_TRUNC, 0600)) >=
                    0) {
                        dup2(fd, 1);
                        dup2(fd, 2);
                        close(fd);
                }
                execl("/usr/sbin/ukdm", "ukdm", "-f", "-c", CONF, "-i", KBD,
                    (char *)NULL);
                _exit(127);
        }
        CHECK(pid > 0);
        /* The greeter up: ukdm reads the FIFO once it shows. */
        for (int i = 0; i < 200 && kbd < 0; i++) {
                if ((kbd = open(KBD, O_WRONLY | O_NONBLOCK)) < 0)
                        pause_ms(50);
        }
        CHECK(kbd >= 0);
        if (kbd >= 0) {
                (void)fcntl(kbd, F_SETFL, 0);
                type("test\twrong\n");
                CHECK(logged("login failed: test (Login incorrect)", 5000));
                type("belka-test\n");   /* the password's field still */
                CHECK(logged("login: test", 5000));
                CHECK(logged("session for test started", 5000));
                for (int i = 0; i < 200 && res[0] == '\0'; i++) {
                        if ((f = fopen(RESULT, "r")) != NULL) {
                                if (fgets(res, sizeof(res), f) == NULL)
                                        res[0] = '\0';
                                fclose(f);
                        }
                        if (res[0] == '\0')
                                pause_ms(50);
                }
                CHECK(strncmp(res, "ok ", 3) == 0);
                if (strncmp(res, "ok ", 3) != 0)
                        fprintf(stderr, "dmtest: the session: %s\n", res);
                {
                        struct dsp *d = dsp_open(SOCK);

                        CHECK(d == NULL && errno == EBUSY);
                        if (d != NULL)
                                dsp_close(d);
                }
                if ((fd = open(GO, O_WRONLY | O_CREAT, 0644)) >= 0)
                        close(fd);
                CHECK(logged("session for test ended (status 0)", 10000));
                ukiyoe_session();
                type("nosuch\tx\n");
                CHECK(logged("login failed: nosuch (Login incorrect)",
                    10000));
        }
        if (pid > 0) {
                kill(pid, SIGTERM);
                for (int i = 0; i < 200; i++) {
                        if (waitpid(pid, &status, WNOHANG) == pid)
                                break;
                        pause_ms(50);
                }
                CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
                CHECK(stat(SOCK, &sb) == -1 && errno == ENOENT);
        }
        if (failures != 0 && (f = fopen(LOG, "r")) != NULL) {
                char line[256];

                while (fgets(line, sizeof(line), f) != NULL)
                        fprintf(stderr, "dmtest: log: %s", line);
                fclose(f);
        }
        if (kbd >= 0)
                close(kbd);
        unlink(KBD);
        unlink(GO);
        unlink(CONF);
        unlink(USESSION);
        printf("dmtest: %d failures\n", failures);
        return failures != 0;
}
