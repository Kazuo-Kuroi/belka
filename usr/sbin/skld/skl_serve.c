/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-15
 * SPDX-License-Identifier: MIT
 */

/*
 * skld's display service (skld -S): the display protocol
 * (usr/lib/libdisplay/display.h) on a listening socket, for one client
 * at a time, over the display the program has taken.
 *
 * - The client's buffers are buffer slots 0 and 1, each the host's
 *   memory (exported to the client, mapped by skld, put in the slot's
 *   GTT entries); slot 2 stays the console's, shown when no client is.
 * - A present writes back the damage's cache lines (the display does
 *   not snoop the CPU's caches) and arms the slot's surface, taken at
 *   the next vertical blank. Each pass of the loop that finds the armed
 *   surface live says so (DSP_EV_PRESENTED). A present before the last
 *   is live replaces it, which is then never said to be shown.
 * - The loop polls the socket for 2 ms while a flip waits, else 50 ms,
 *   and pets the claim's watchdog each pass.
 * - A client that goes, or breaks the protocol, is dropped: the cursor
 *   hidden, the console's buffer shown again, its buffers freed.
 *
 * A client's requests are read whole once one begins: a client that
 * stops partway holds the service. The one client is the display
 * server, which the display manager starts.
 */

#define _XOPEN_SOURCE 700

#include <sys/socket.h>

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "skl.h"
#include "../../lib/libdisplay/display.h"

#define NSLOTS          2               /* the client's: 0 and 1 */

static struct serve {
        struct skl_host *h;
        int             client;         /* -1: none */
        struct skl_sbuf buf[NSLOTS];
        uint32_t        nextid;
        int             pending;        /* slot armed, not yet live; -1 */
        int             shown;          /* slot live, or -1 */
        int             hotx, hoty;
        int             curx, cury, curvis;
        union {
                uint8_t                 b[DSP_MAXBODY];
                struct dsp_cursor_image ci;
        } in;
} sv;

static uint64_t
now_us(void)
{
        struct timespec ts;

        clock_gettime(CLOCK_MONOTONIC, &ts);
        return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

/* Cache lines from p for len bytes written back to memory. */
static void
writeback(volatile const uint8_t *p, size_t len)
{
#if defined(__x86_64__) || defined(__i386__)
        uintptr_t a = (uintptr_t)p & ~(uintptr_t)63, end = (uintptr_t)p + len;

        for (; a < end; a += 64)
                __asm__ __volatile__("clflush %0" ::
                    "m"(*(volatile const char *)a));
        __asm__ __volatile__("mfence" ::: "memory");
#else
        (void)p;
        (void)len;
        __sync_synchronize();
#endif
}

static int
reply(uint32_t type, uint32_t seq, int error, const void *body, size_t len,
    int fd)
{
        return dsp_send(sv.client, type, seq, error, error == 0 ? body : NULL,
            error == 0 ? len : 0, error == 0 ? fd : -1);
}

static int
slot_of(uint32_t id)
{
        for (int i = 0; i < NSLOTS; i++)
                if (id != 0 && sv.buf[i].sb_id == id)
                        return i;
        return -1;
}

/* The console's buffer shown, waited for. */
static void
show_console(void)
{
        struct skl_disp *d = sv.h->h_d;

        skl_flip(d, SKL_CONS_BUF);
        (void)skl_flip_wait(d, 200);
        sv.pending = sv.shown = -1;
}

static void
free_slot(int i)
{
        if (sv.pending == i || sv.shown == i)
                show_console();
        sv.h->h_buf_free(sv.h, (unsigned int)i, &sv.buf[i]);
        memset(&sv.buf[i], 0, sizeof(sv.buf[i]));
        sv.buf[i].sb_fd = -1;
}

static void
drop_client(void)
{
        if (sv.client < 0)
                return;
        close(sv.client);
        sv.client = -1;
        if (sv.curvis)
                skl_cursor_show(sv.h->h_d, 0);
        sv.curvis = 0;
        show_console();
        for (int i = 0; i < NSLOTS; i++)
                if (sv.buf[i].sb_id != 0)
                        free_slot(i);
}

static void
cursor_place(void)
{
        skl_cursor_move(sv.h->h_d, sv.curx - sv.hotx, sv.cury - sv.hoty);
}

static int
do_outputs(uint32_t seq)
{
        static uint8_t b[sizeof(uint32_t) + sizeof(struct dsp_output) +
            DSP_MAXMODES * sizeof(struct dsp_mode)];
        struct skl_host *h = sv.h;
        struct dsp_output o;
        uint32_t one = 1;
        size_t off = 0;

        memset(&o, 0, sizeof(o));
        o.id = 0;
        o.connected = 1;
        o.mmwidth = h->h_mmw;
        o.mmheight = h->h_mmh;
        o.nmodes = h->h_nmodes < DSP_MAXMODES ? h->h_nmodes : DSP_MAXMODES;
        snprintf(o.name, sizeof(o.name), "%s", h->h_name);
        memcpy(b, &one, sizeof(one));
        off += sizeof(one);
        memcpy(b + off, &o, sizeof(o));
        off += sizeof(o);
        for (uint32_t i = 0; i < o.nmodes; i++) {
                const struct skl_mode *m = &h->h_modes[i];
                struct dsp_mode dm = { m->sm_hdisp, m->sm_vdisp,
                    skl_mode_mhz(m), m->sm_khz,
                    ((int)i == h->h_pref ? DSP_MODE_PREFERRED : 0) |
                    ((int)i == h->h_cur ? DSP_MODE_CURRENT : 0) };

                memcpy(b + off, &dm, sizeof(dm));
                off += sizeof(dm);
        }
        return reply(DSP_OUTPUTS, seq, 0, b, off, -1);
}

static int
do_setmode(uint32_t seq, const struct dsp_setmode *r)
{
        struct skl_host *h = sv.h;
        struct dsp_size sz;
        const char *why = "";

        if (r->output != 0 || r->mode >= h->h_nmodes)
                return reply(DSP_SETMODE, seq, EINVAL, NULL, 0, -1);
        for (int i = 0; i < NSLOTS; i++)
                if (sv.buf[i].sb_id != 0)
                        return reply(DSP_SETMODE, seq, EBUSY, NULL, 0, -1);
        if ((int)r->mode != h->h_cur) {
                if (sv.curvis)
                        skl_cursor_show(h->h_d, 0);
                sv.curvis = 0;
                if (h->h_setmode(h, r->mode, &why) != 0) {
                        fprintf(stderr, "skld: mode %u: %s\n", r->mode, why);
                        return reply(DSP_SETMODE, seq, EIO, NULL, 0, -1);
                }
                h->h_cur = (int)r->mode;
                sv.pending = sv.shown = -1;
        }
        sz.width = h->h_d->sd_width;
        sz.height = h->h_d->sd_height;
        return reply(DSP_SETMODE, seq, 0, &sz, sizeof(sz), -1);
}

static int
do_create(uint32_t seq, const struct dsp_create *r)
{
        struct skl_disp *d = sv.h->h_d;
        struct dsp_buffer b;
        int i, e;

        if (r->width != d->sd_width || r->height != d->sd_height ||
            r->format != DSP_FMT_XRGB8888)
                return reply(DSP_CREATE, seq, EINVAL, NULL, 0, -1);
        for (i = 0; i < NSLOTS && sv.buf[i].sb_id != 0; i++)
                ;
        if (i == NSLOTS)
                return reply(DSP_CREATE, seq, ENOSPC, NULL, 0, -1);
        memset(&sv.buf[i], 0, sizeof(sv.buf[i]));
        if (sv.h->h_buf_new(sv.h, (unsigned int)i, &sv.buf[i]) != 0) {
                e = errno != 0 ? errno : ENOMEM;
                memset(&sv.buf[i], 0, sizeof(sv.buf[i]));
                return reply(DSP_CREATE, seq, e, NULL, 0, -1);
        }
        if (++sv.nextid == 0)
                sv.nextid = 1;
        sv.buf[i].sb_id = sv.nextid;
        b.id = sv.buf[i].sb_id;
        b.pitch = d->sd_pitch;
        b.size = sv.buf[i].sb_size;
        e = reply(DSP_CREATE, seq, 0, &b, sizeof(b), sv.buf[i].sb_fd);
        close(sv.buf[i].sb_fd);         /* the client's now */
        sv.buf[i].sb_fd = -1;
        return e;
}

static int
do_present(uint32_t seq, const struct dsp_present *p, size_t len)
{
        struct skl_disp *d = sv.h->h_d;
        const struct dsp_rect *r = (const struct dsp_rect *)(p + 1);
        int i = slot_of(p->id);

        if (i < 0 || p->nrects > DSP_MAXRECTS ||
            len != sizeof(*p) + p->nrects * sizeof(*r))
                return reply(DSP_PRESENT, seq, EINVAL, NULL, 0, -1);
        if (p->nrects == 0)
                writeback(sv.buf[i].sb_va, (size_t)d->sd_pitch *
                    d->sd_height);
        for (uint32_t k = 0; k < p->nrects; k++) {
                int64_t x0 = r[k].x, y0 = r[k].y;
                int64_t x1 = x0 + r[k].w, y1 = y0 + r[k].h;

                if (x0 < 0)
                        x0 = 0;
                if (y0 < 0)
                        y0 = 0;
                if (x1 > (int64_t)d->sd_width)
                        x1 = d->sd_width;
                if (y1 > (int64_t)d->sd_height)
                        y1 = d->sd_height;
                for (int64_t y = y0; y < y1 && x0 < x1; y++)
                        writeback(sv.buf[i].sb_va + (size_t)y * d->sd_pitch +
                            (size_t)x0 * 4, (size_t)(x1 - x0) * 4);
        }
        skl_flip(d, (unsigned int)i);
        sv.pending = i;
        return reply(DSP_PRESENT, seq, 0, NULL, 0, -1);
}

static int
do_cursor_image(uint32_t seq)
{
        volatile uint32_t *c = sv.h->h_cursor(sv.h);

        for (unsigned int k = 0; k < DSP_CURSOR_SIZE * DSP_CURSOR_SIZE; k++)
                c[k] = sv.in.ci.pixels[k];
        sv.h->h_cursor_sync(sv.h);
        sv.hotx = sv.in.ci.hotx;
        sv.hoty = sv.in.ci.hoty;
        if (sv.hotx < 0 || sv.hotx >= DSP_CURSOR_SIZE)
                sv.hotx = 0;
        if (sv.hoty < 0 || sv.hoty >= DSP_CURSOR_SIZE)
                sv.hoty = 0;
        cursor_place();
        return reply(DSP_CURSOR_IMAGE, seq, 0, NULL, 0, -1);
}

static int
do_cursor_move(uint32_t seq, const struct dsp_cursor_move *m)
{
        sv.curx = m->x;
        sv.cury = m->y;
        cursor_place();
        if ((m->visible != 0) != sv.curvis) {
                sv.curvis = m->visible != 0;
                skl_cursor_show(sv.h->h_d, sv.curvis);
        }
        return reply(DSP_CURSOR_MOVE, seq, 0, NULL, 0, -1);
}

static int
do_state(uint32_t seq)
{
        struct skl_disp *d = sv.h->h_d;
        struct dsp_state st;
        uint32_t live = skl_live(d);

        memset(&st, 0, sizeof(st));
        for (int i = 0; i < NSLOTS; i++)
                if (sv.buf[i].sb_id != 0 && live == d->sd_buf[i])
                        st.live = sv.buf[i].sb_id;
        st.width = d->sd_width;
        st.height = d->sd_height;
        st.frame = skl_frame(d);
        st.curx = sv.curx;
        st.cury = sv.cury;
        st.curvisible = (uint32_t)sv.curvis;
        return reply(DSP_STATE, seq, 0, &st, sizeof(st), -1);
}

/* One request from the client: 0, or -1 to drop it. */
static int
request(void)
{
        struct dsp_hdr hd;
        int fd, r;

        if (dsp_recv(sv.client, &hd, sv.in.b, sizeof(sv.in.b), &fd) != 0)
                return -1;
        if (fd >= 0)
                close(fd);              /* clients send none */
        if (hd.h_seq == 0)
                return -1;
#define BODY(type) (hd.h_len == sizeof(type))
        switch (hd.h_type) {
        case DSP_HELLO: {
                struct dsp_hello hello;

                if (!BODY(struct dsp_hello))
                        return -1;
                memset(&hello, 0, sizeof(hello));
                hello.version = DSP_VERSION;
                hello.noutputs = 1;
                snprintf(hello.driver, sizeof(hello.driver), "skld");
                r = reply(DSP_HELLO, hd.h_seq, 0, &hello, sizeof(hello), -1);
                break;
        }
        case DSP_OUTPUTS:
                r = do_outputs(hd.h_seq);
                break;
        case DSP_SETMODE:
                if (!BODY(struct dsp_setmode))
                        return -1;
                r = do_setmode(hd.h_seq, (struct dsp_setmode *)sv.in.b);
                break;
        case DSP_CREATE:
                if (!BODY(struct dsp_create))
                        return -1;
                r = do_create(hd.h_seq, (struct dsp_create *)sv.in.b);
                break;
        case DSP_DESTROY: {
                int i;

                if (!BODY(struct dsp_id))
                        return -1;
                if ((i = slot_of(((struct dsp_id *)sv.in.b)->id)) >= 0)
                        free_slot(i);
                r = reply(DSP_DESTROY, hd.h_seq, i < 0 ? EINVAL : 0, NULL, 0,
                    -1);
                break;
        }
        case DSP_PRESENT:
                if (hd.h_len < sizeof(struct dsp_present))
                        return -1;
                r = do_present(hd.h_seq, (struct dsp_present *)sv.in.b,
                    hd.h_len);
                break;
        case DSP_CURSOR_IMAGE:
                if (!BODY(struct dsp_cursor_image))
                        return -1;
                r = do_cursor_image(hd.h_seq);
                break;
        case DSP_CURSOR_MOVE:
                if (!BODY(struct dsp_cursor_move))
                        return -1;
                r = do_cursor_move(hd.h_seq,
                    (struct dsp_cursor_move *)sv.in.b);
                break;
        case DSP_STATE:
                r = do_state(hd.h_seq);
                break;
        default:
                r = reply(hd.h_type, hd.h_seq, ENOSYS, NULL, 0, -1);
                break;
        }
#undef BODY
        return r;
}

/* A new connection: the client, or told EBUSY (its first request's). */
static void
accept_one(int s)
{
        int c = accept(s, NULL, NULL);

        if (c < 0)
                return;
        if (sv.client >= 0) {
                (void)dsp_send(c, DSP_HELLO, 1, EBUSY, NULL, 0, -1);
                close(c);
                return;
        }
        sv.client = c;
        sv.hotx = sv.hoty = sv.curx = sv.cury = sv.curvis = 0;
}

/* The armed surface live: said to the client. */
static void
check_flip(void)
{
        struct skl_disp *d = sv.h->h_d;
        struct dsp_presented ev;

        if (sv.pending < 0 || skl_live(d) != d->sd_buf[sv.pending])
                return;
        sv.shown = sv.pending;
        sv.pending = -1;
        ev.id = sv.buf[sv.shown].sb_id;
        ev.frame = skl_frame(d);
        ev.usec = now_us();
        if (sv.client >= 0 && dsp_send(sv.client, DSP_EV_PRESENTED, 0, 0, &ev,
            sizeof(ev), -1) != 0)
                drop_client();
}

int
skl_serve(struct skl_host *h, int s, volatile const sig_atomic_t *stop)
{
        memset(&sv, 0, sizeof(sv));
        sv.h = h;
        sv.client = -1;
        sv.pending = sv.shown = -1;
        for (int i = 0; i < NSLOTS; i++)
                sv.buf[i].sb_fd = -1;
        while (!*stop) {
                struct pollfd p[2] = { { s, POLLIN, 0 },
                    { sv.client, POLLIN, 0 } };
                int n = sv.client >= 0 ? 2 : 1;

                h->h_pet(h);
                if (poll(p, (nfds_t)n, sv.pending >= 0 ? 2 : 50) < 0 &&
                    errno != EINTR)
                        break;
                check_flip();
                if (n == 2 && p[1].revents != 0 && request() != 0)
                        drop_client();
                if ((p[0].revents & POLLIN) != 0)
                        accept_one(s);
        }
        drop_client();
        return 0;
}
