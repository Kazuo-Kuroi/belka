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
 *
 * disptest [-m] SOCKET drives a display service already running (skld
 * -S on a real GPU) instead, and shows what it does: colour bars in two
 * buffers, flipped each second for ten seconds, a cursor crossing the
 * screen, each present's event awaited and its latency said. With -m it
 * first sets the monitor's preferred mode, and at the end the one it
 * found. It says what it does as it goes, then the failures. A SOCKET
 * of "-" is the display a session was handed (DSP_FD, ukdm(8)), so
 * that a ~/.session of "exec /usr/tests/disptest -" shows it working.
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
                /* Every mode offered within HDMI's clock on Skylake. */
                for (uint32_t i = 0; i < outs[0].nmodes; i++)
                        CHECK(modes[i].khz <= 300000);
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

/* Colour bars, and a frame with the buffer's number in its width. */
static void
draw_bars(struct dsp_buf *b, unsigned int which)
{
        static const uint32_t bar[8] = { 0xffffff, 0xffff00, 0x00ffff,
            0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0x000000 };
        uint32_t stride = b->pitch / 4, border = 8 + 24 * which;

        for (uint32_t y = 0; y < b->height; y++)
                for (uint32_t x = 0; x < b->width; x++) {
                        uint32_t c = bar[(which ? 7 - x * 8 / b->width :
                            x * 8 / b->width) & 7];

                        if (x < border || y < border ||
                            x >= b->width - border || y >= b->height - border)
                                c = 0x808080;
                        b->pixels[y * stride + x] = c;
                }
}

/* The arrow: white with a black edge, its hot spot its tip. */
static void
make_arrow(uint32_t *a)
{
        memset(a, 0, DSP_CURSOR_SIZE * DSP_CURSOR_SIZE * sizeof(*a));
        for (int y = 0; y < 20; y++)
                for (int x = 0; x <= y && x < 14; x++)
                        a[y * DSP_CURSOR_SIZE + x] = x == 0 || x == y ||
                            x == 13 || y == 19 ? 0xff000000u : 0xffffffffu;
}

/* A running service, shown working. */
static int
live(const char *path, int setpref)
{
        static struct dsp_mode modes[DSP_MAXOUTPUTS * DSP_MAXMODES];
        static uint32_t arrow[DSP_CURSOR_SIZE * DSP_CURSOR_SIZE];
        struct dsp_output outs[DSP_MAXOUTPUTS];
        struct dsp_buf buf[2];
        struct dsp_size sz;
        struct dsp_state st;
        struct dsp *d = dsp_open(strcmp(path, "-") == 0 ? NULL : path);
        int n, cur = -1, pref = -1, made = 0, shown = 0;
        uint64_t worst = 0, sum = 0;

        if (d == NULL) {
                fprintf(stderr, "disptest: %s: %s\n", path, strerror(errno));
                return 1;
        }
        printf("disptest: connected to %s\n", dsp_driver(d));
        n = dsp_outputs(d, outs, modes, DSP_MAXOUTPUTS);
        CHECK(n >= 1);
        if (n < 1)
                goto out;
        printf("disptest: output %s, %u x %u mm, %u modes:\n", outs[0].name,
            outs[0].mmwidth, outs[0].mmheight, outs[0].nmodes);
        for (uint32_t i = 0; i < outs[0].nmodes; i++) {
                printf("  %2u %ux%u %u.%03u Hz %u kHz%s%s\n", i,
                    modes[i].width, modes[i].height, modes[i].mhz / 1000,
                    modes[i].mhz % 1000, modes[i].khz,
                    (modes[i].flags & DSP_MODE_CURRENT) ? " current" : "",
                    (modes[i].flags & DSP_MODE_PREFERRED) ? " preferred" :
                    "");
                if ((modes[i].flags & DSP_MODE_CURRENT) != 0)
                        cur = (int)i;
                if ((modes[i].flags & DSP_MODE_PREFERRED) != 0 && pref < 0)
                        pref = (int)i;
        }
        CHECK(cur >= 0);
        if (cur < 0)
                goto out;
        if (setpref && pref >= 0 && pref != cur) {
                printf("disptest: setting mode %d\n", pref);
                CHECK(dsp_setmode(d, 0, (uint32_t)pref, &sz) == 0);
        } else {
                CHECK(dsp_setmode(d, 0, (uint32_t)cur, &sz) == 0);
        }
        CHECK(dsp_state(d, &st) == 0);
        printf("disptest: %ux%u, frame %u\n", st.width, st.height, st.frame);
        sz.width = st.width;
        sz.height = st.height;
        for (made = 0; made < 2; made++)
                if (dsp_create(d, sz.width, sz.height, &buf[made]) != 0) {
                        fprintf(stderr, "disptest: buffer: %s\n",
                            strerror(errno));
                        failures++;
                        goto free;
                }
        draw_bars(&buf[0], 0);
        draw_bars(&buf[1], 1);
        make_arrow(arrow);
        CHECK(dsp_cursor_image(d, arrow, 0, 0) == 0);
        for (unsigned int sec = 0; sec < 10; sec++) {
                struct timespec t0, t1;
                struct dsp_event ev;
                struct dsp_buf *b = &buf[sec % 2];
                uint64_t us;

                clock_gettime(CLOCK_MONOTONIC, &t0);
                CHECK(dsp_present(d, b, NULL, 0) == 0);
                if (!event(d, &ev) || ev.presented.id != b->id) {
                        CHECK(!"the present was said to be shown");
                        continue;
                }
                clock_gettime(CLOCK_MONOTONIC, &t1);
                us = (uint64_t)(((int64_t)t1.tv_sec - t0.tv_sec) * 1000000 +
                    ((int64_t)t1.tv_nsec - t0.tv_nsec) / 1000);
                shown++;
                sum += us;
                if (us > worst)
                        worst = us;
                /* The cursor across, for the rest of the second. */
                for (unsigned int k = 0; k < 50; k++) {
                        int x = (int)((sec * 50 + k) * (sz.width - 1) / 500);

                        CHECK(dsp_cursor_move(d, x, (int)sz.height / 2, 1) ==
                            0);
                        pause_ms(20);
                }
        }
        printf("disptest: %d of 10 presents shown, %llu us on average, "
            "%llu at worst\n", shown, shown ? (unsigned long long)(sum /
            (unsigned)shown) : 0ull, (unsigned long long)worst);
        CHECK(dsp_cursor_move(d, 0, 0, 0) == 0);
free:
        while (made > 0)
                CHECK(dsp_destroy(d, &buf[--made]) == 0);
        if (setpref && pref >= 0 && pref != cur) {
                printf("disptest: setting mode %d back\n", cur);
                CHECK(dsp_setmode(d, 0, (uint32_t)cur, &sz) == 0);
        }
out:
        dsp_close(d);
        printf("disptest: %d failures\n", failures);
        return failures != 0;
}

int
main(int argc, char **argv)
{
        char path[64];
        struct dsp *d = NULL;
        struct dsp_state st;
        struct stat sb;
        pid_t pid;
        int status = -1;

        setvbuf(stdout, NULL, _IOLBF, 0);
        if (argc == 2 && (argv[1][0] != '-' || strcmp(argv[1], "-") == 0))
                return live(argv[1], 0);
        if (argc == 3 && strcmp(argv[1], "-m") == 0)
                return live(argv[2], 1);
        if (argc != 1) {
                fprintf(stderr, "usage: disptest [[-m] socket]\n");
                return 2;
        }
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
