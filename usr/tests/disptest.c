/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-15
 * SPDX-License-Identifier: MIT
 */

/*
 * disptest: the display protocol (libdisplay), against skld serving the
 * made-up GPU (skld -S -F), as a display server would use it. It finds
 * the output and its modes, sets the current one, makes two buffers
 * (and is refused a third, and one of the wrong size), draws, presents
 * each and waits to be told it is shown, moves the cursor, frees the
 * buffers, and checks that a second client is refused while one is
 * connected, and that another may connect once it has gone. It prints
 * only "disptest: N failures".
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

static int failures;

#define CHECK(c) do {                                                   \
                if (!(c)) {                                             \
                        fprintf(stderr, "disptest: %d: %s\n", __LINE__, \
                            #c);                                        \
                        failures++;                                     \
                }                                                       \
        } while (0)

static void
pause_ms(unsigned int ms)
{
        struct timespec ts = { 0, (long)ms * 1000000 };

        nanosleep(&ts, NULL);
}

/* The next event, if it comes within a second: 1, or 0. */
static int
event(struct dsp *d, struct dsp_event *ev)
{
        for (int i = 0; i < 100; i++) {
                int r = dsp_event(d, ev, 0);

                if (r != 0)
                        return r > 0;
                pause_ms(10);
        }
        return 0;
}

static void
test_client(struct dsp *d, const char *path)
{
        static struct dsp_mode modes[DSP_MAXOUTPUTS * DSP_MAXMODES];
        static uint32_t arrow[DSP_CURSOR_SIZE * DSP_CURSOR_SIZE];
        struct dsp_output outs[DSP_MAXOUTPUTS];
        struct dsp_buf a, b, c;
        struct dsp_size sz = { 0, 0 };
        struct dsp_state st;
        struct dsp_event ev;
        struct dsp_rect r = { 10, 20, 100, 50 };
        int n, cur = -1, ncur = 0;

        CHECK(strcmp(dsp_driver(d), "skld") == 0);
        CHECK(dsp_open(path) == NULL && errno == EBUSY);

        n = dsp_outputs(d, outs, modes, DSP_MAXOUTPUTS);
        CHECK(n == 1);
        if (n != 1)
                return;
        CHECK(outs[0].connected && outs[0].nmodes > 0 &&
            strncmp(outs[0].name, "DDI-B", 5) == 0);
        for (uint32_t i = 0; i < outs[0].nmodes; i++)
                if ((modes[i].flags & DSP_MODE_CURRENT) != 0) {
                        cur = (int)i;
                        ncur++;
                }
        CHECK(ncur == 1 && cur >= 0);
        if (cur < 0)
                return;
        /*
         * The made-up firmware's mode: 1920x1080 on the NUC's 108 MHz
         * clock. Its monitor prefers 1080p60, and names itself.
         */
        CHECK(modes[cur].width == 1920 && modes[cur].height == 1080 &&
            modes[cur].khz == 108000 && modes[cur].mhz > 0);
        {
                int pref = -1;

                for (uint32_t i = 0; i < outs[0].nmodes; i++)
                        if ((modes[i].flags & DSP_MODE_PREFERRED) != 0 &&
                            pref < 0)
                                pref = (int)i;
                CHECK(pref >= 0 && outs[0].nmodes > 1 && strlen(outs[0].name) >
                    strlen("DDI-B: ") && outs[0].mmwidth > 0);
                /* A mode the made-up GPU cannot set: refused, kept. */
                if (pref >= 0 && pref != cur)
                        CHECK(dsp_setmode(d, 0, (uint32_t)pref, &sz) == -1 &&
                            errno == EIO);
        }
        CHECK(dsp_setmode(d, 0, (uint32_t)cur, &sz) == 0 &&
            sz.width == 1920 && sz.height == 1080);
        CHECK(dsp_setmode(d, 0, outs[0].nmodes, &sz) == -1 &&
            errno == EINVAL);
        CHECK(dsp_setmode(d, 1, 0, &sz) == -1 && errno == EINVAL);

        /* Buffers: two, the mode's size. */
        CHECK(dsp_create(d, 640, 480, &a) == -1 && errno == EINVAL);
        CHECK(dsp_create(d, sz.width, sz.height, &a) == 0);
        CHECK(dsp_create(d, sz.width, sz.height, &b) == 0);
        CHECK(dsp_create(d, sz.width, sz.height, &c) == -1 &&
            errno == ENOSPC);
        CHECK(a.id != 0 && b.id != 0 && a.id != b.id &&
            a.pitch >= sz.width * 4 && a.size >= (size_t)a.pitch * sz.height);
        CHECK(dsp_state(d, &st) == 0 && st.live == 0 &&
            st.width == sz.width && st.height == sz.height);
        CHECK(dsp_setmode(d, 0, (uint32_t)cur, &sz) == -1 && errno == EBUSY);

        /* Draw, present, be told. */
        for (uint32_t y = 0; y < sz.height; y++)
                for (uint32_t x = 0; x < sz.width; x++) {
                        a.pixels[y * (a.pitch / 4) + x] = 0x00203040;
                        b.pixels[y * (b.pitch / 4) + x] = 0x00ff8000;
                }
        CHECK(dsp_present(d, &a, &r, 1) == 0);
        CHECK(event(d, &ev) && ev.type == DSP_EV_PRESENTED &&
            ev.presented.id == a.id);
        CHECK(dsp_state(d, &st) == 0 && st.live == a.id);
        CHECK(dsp_present(d, &b, NULL, 0) == 0);
        CHECK(event(d, &ev) && ev.presented.id == b.id);
        CHECK(dsp_state(d, &st) == 0 && st.live == b.id);
        {
                struct dsp_buf bad = a;

                bad.id = 9999;
                CHECK(dsp_present(d, &bad, NULL, 0) == -1 &&
                    errno == EINVAL);
        }

        /* The cursor. */
        for (int y = 0; y < 16; y++)
                for (int x = 0; x <= y && x < 16; x++)
                        arrow[y * DSP_CURSOR_SIZE + x] = 0xffffffffu;
        CHECK(dsp_cursor_image(d, arrow, 1, 1) == 0);
        CHECK(dsp_cursor_move(d, 300, 200, 1) == 0);
        CHECK(dsp_state(d, &st) == 0 && st.curx == 300 && st.cury == 200 &&
            st.curvisible == 1);
        CHECK(dsp_cursor_move(d, 301, 201, 0) == 0);
        CHECK(dsp_state(d, &st) == 0 && st.curvisible == 0);

        /* Freed: the one not shown, then the one shown. */
        CHECK(dsp_destroy(d, &a) == 0);
        CHECK(dsp_state(d, &st) == 0 && st.live == b.id);
        CHECK(dsp_destroy(d, &b) == 0);
        CHECK(dsp_state(d, &st) == 0 && st.live == 0);
        c.id = 4242;
        c.pixels = NULL;
        c.size = 0;
        c.fd = -1;
        CHECK(dsp_destroy(d, &c) == -1 && errno == EINVAL);
}

int
main(void)
{
        char path[64];
        struct dsp *d = NULL;
        struct dsp_state st;
        struct stat sb;
        pid_t pid;
        int status = -1;

        snprintf(path, sizeof(path), "/tmp/disptest-%d", (int)getpid());
        if ((pid = fork()) == 0) {
                int null = open("/dev/null", O_WRONLY);

                if (null >= 0) {
                        dup2(null, 1);
                        dup2(null, 2);   /* the refused mode, said */
                        close(null);
                }
                execl("/usr/sbin/skld", "skld", "-S", "-F", "-p", path,
                    (char *)NULL);
                _exit(127);
        }
        CHECK(pid > 0);
        for (int i = 0; i < 100 && d == NULL; i++) {
                if ((d = dsp_open(path)) == NULL)
                        pause_ms(50);
        }
        CHECK(d != NULL);
        if (d != NULL) {
                CHECK(stat(path, &sb) == 0 && S_ISSOCK(sb.st_mode) &&
                    (sb.st_mode & 0777) == 0600);
                test_client(d, path);
                /* Some buffers left: the service frees them. */
                {
                        struct dsp_buf x;

                        CHECK(dsp_create(d, 1920, 1080, &x) == 0);
                        CHECK(dsp_present(d, &x, NULL, 0) == 0);
                }
                dsp_close(d);
                d = NULL;
                for (int i = 0; i < 100 && d == NULL; i++) {
                        if ((d = dsp_open(path)) == NULL)
                                pause_ms(20);
                }
                CHECK(d != NULL);
                if (d != NULL) {
                        CHECK(dsp_state(d, &st) == 0 && st.live == 0);
                        dsp_close(d);
                }
        }
        if (pid > 0) {
                kill(pid, SIGTERM);
                CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
                    WEXITSTATUS(status) == 0);
                CHECK(stat(path, &sb) == -1 && errno == ENOENT);
        }
        printf("disptest: %d failures\n", failures);
        return failures != 0;
}
