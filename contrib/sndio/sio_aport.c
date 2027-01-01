/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-31
 * SPDX-License-Identifier: MIT
 */

/*
 * Belka: libsndio's one back end, audiod(8) through libaport. Every
 * device name sio_open takes (default, snd/..., rsnd/...) is audiod's,
 * which plays on the device audioctl(1) chose.
 *
 * A stream is a port: playing, a connection's port; recording, another
 * connection's recording port (root and the group audio only); both, two
 * connections. The parameters are what audiod takes: signed
 * little-endian 16-bit samples, or 24 or 32 bits in 4 bytes (24 are MSB
 * aligned, so both are audiod's 32-bit samples), 44100 or 48000 frames
 * a second, one or two channels. The ring is the buffer (bufsz frames,
 * a multiple of round, 10 ms), and audiod wakes the client when a round
 * is free or filled.
 *
 * The port opens at sio_start. Playing, it starts once the ring is full,
 * or at sio_stop, which plays what is written and then stops, as sndio's
 * devices do; recording, at once. The position (sio_onmove) counts the
 * frames audiod has taken from the ring (playing) or put in it
 * (recording). The volume (sio_setvol, 0 to SIO_MAXVOL) is the port's
 * level, 20 * log10(vol / SIO_MAXVOL) dB, 0 muted.
 */

#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "debug.h"
#include "sio_priv.h"
#include "../../usr/lib/libaport/aport.h"

#define NENDS           2               /* playing, recording */
#define PLAY            0
#define REC             1

struct aport_hdl {
        struct sio_hdl  sio;            /* first: libsndio's */
        struct aport    *ap[NENDS];     /* connections, or NULL */
        int             opened;         /* ports opened with par */
        int             pending;        /* playing: to start when full */
        uint64_t        base[NENDS];    /* position at start */
        uint64_t        wstart;         /* playing: frames written then */
        uint64_t        moved;          /* frames reported */
        unsigned char   part[8];        /* a frame, partly written */
        unsigned int    npart;
        unsigned char   rpart[8];       /* a frame, partly read */
        unsigned int    nrpart, rpartoff;
        unsigned int    vol;
        struct sio_par  par;
};

static void aport_close(struct sio_hdl *);
static int aport_setpar(struct sio_hdl *, struct sio_par *);
static int aport_getpar(struct sio_hdl *, struct sio_par *);
static int aport_getcap(struct sio_hdl *, struct sio_cap *);
static size_t aport_write(struct sio_hdl *, const void *, size_t);
static size_t aport_read(struct sio_hdl *, void *, size_t);
static int aport_start(struct sio_hdl *);
static int aport_stop(struct sio_hdl *);
static int aport_flush(struct sio_hdl *);
static int aport_nfds(struct sio_hdl *);
static int aport_pollfd(struct sio_hdl *, struct pollfd *, int);
static int aport_revents(struct sio_hdl *, struct pollfd *);
static int aport_setvol(struct sio_hdl *, unsigned int);
static void aport_getvol(struct sio_hdl *);

static struct sio_ops aport_ops = {
        aport_close,
        aport_setpar,
        aport_getpar,
        aport_getcap,
        aport_write,
        aport_read,
        aport_start,
        aport_stop,
        aport_flush,
        aport_nfds,
        aport_pollfd,
        aport_revents,
        aport_setvol,
        aport_getvol
};

static unsigned int
framebytes(const struct aport_hdl *h, int end)
{
        return h->par.bps * (end == PLAY ? h->par.pchan : h->par.rchan);
}

/* The parameters asked for (~0U: as they are), as audiod takes them. */
static void
fix_par(struct aport_hdl *h, const struct sio_par *p)
{
        struct sio_par *q = &h->par;
        unsigned int frames;

        if (p->bits != ~0U) {
                if (p->bits <= 16) {
                        q->bits = 16;
                        q->bps = 2;
                } else {
                        q->bits = p->bits == 24 ? 24 : 32;
                        q->bps = 4;
                }
        }
        q->sig = 1;
        q->le = 1;
        q->msb = 1;
        if (p->pchan != ~0U)
                q->pchan = p->pchan == 1 ? 1 : 2;
        if (p->rchan != ~0U)
                q->rchan = p->rchan == 1 ? 1 : 2;
        if (p->rate != ~0U)
                q->rate = p->rate <= 46050 ? 44100 : 48000;
        if (p->xrun != ~0U)
                q->xrun = p->xrun;
        q->round = q->rate / 100;
        frames = p->appbufsz != ~0U ? p->appbufsz : q->appbufsz;
        if (frames < AP_MINFRAMES)
                frames = AP_MINFRAMES;
        if (frames > AP_MAXFRAMES)
                frames = AP_MAXFRAMES;
        frames = (frames + q->round - 1) / q->round * q->round;
        if (frames < 2 * q->round)
                frames = 2 * q->round;
        if (frames > AP_MAXFRAMES)
                frames -= q->round;
        q->appbufsz = q->bufsz = frames;
}

struct sio_hdl *
_sio_aport_open(const char *str, unsigned int mode, int nbio)
{
        struct aport_hdl *h;

        (void)str;
        if ((h = calloc(1, sizeof(*h))) == NULL)
                return NULL;
        _sio_create(&h->sio, &aport_ops, mode, nbio);
        if (((mode & SIO_PLAY) &&
            (h->ap[PLAY] = ap_connect(NULL)) == NULL) ||
            ((mode & SIO_REC) &&
            (h->ap[REC] = ap_connect(NULL)) == NULL)) {
                DPERROR("sio_aport_open: audiod");
                aport_close(&h->sio);
                return NULL;
        }
        h->par.bits = 16;
        h->par.bps = 2;
        h->par.pchan = h->par.rchan = 2;
        h->par.rate = 48000;
        h->par.xrun = SIO_IGNORE;
        h->par.appbufsz = 48000 / 5;
        h->vol = SIO_MAXVOL;
        {
                struct sio_par asis;

                memset(&asis, 0xff, sizeof(asis));
                fix_par(h, &asis);
        }
        return &h->sio;
}

static void
aport_close(struct sio_hdl *sh)
{
        struct aport_hdl *h = (struct aport_hdl *)sh;

        for (int e = 0; e < NENDS; e++)
                if (h->ap[e] != NULL)
                        ap_close(h->ap[e]);
        free(h);
}

/* Each connection again, for a port with other parameters. */
static int
reconnect(struct aport_hdl *h)
{
        for (int e = 0; e < NENDS; e++) {
                if (h->ap[e] == NULL)
                        continue;
                ap_close(h->ap[e]);
                if ((h->ap[e] = ap_connect(NULL)) == NULL) {
                        h->sio.eof = 1;
                        return 0;
                }
        }
        h->opened = 0;
        return 1;
}

static int
aport_setpar(struct sio_hdl *sh, struct sio_par *p)
{
        struct aport_hdl *h = (struct aport_hdl *)sh;
        struct sio_par old = h->par;

        fix_par(h, p);
        if (h->opened && memcmp(&old, &h->par, sizeof(old)) != 0)
                return reconnect(h);
        return 1;
}

static int
aport_getpar(struct sio_hdl *sh, struct sio_par *p)
{
        struct aport_hdl *h = (struct aport_hdl *)sh;

        *p = h->par;
        return 1;
}

static int
aport_getcap(struct sio_hdl *sh, struct sio_cap *cap)
{
        static const unsigned int bits[] = { 16, 24, 32 };

        (void)sh;
        memset(cap, 0, sizeof(*cap));
        for (int i = 0; i < 3; i++) {
                cap->enc[i].bits = bits[i];
                cap->enc[i].bps = SIO_BPS(bits[i]);
                cap->enc[i].sig = 1;
                cap->enc[i].le = 1;
                cap->enc[i].msb = 1;
        }
        cap->pchan[0] = cap->rchan[0] = 1;
        cap->pchan[1] = cap->rchan[1] = 2;
        cap->rate[0] = 44100;
        cap->rate[1] = 48000;
        cap->nconf = 1;
        cap->confs[0].enc = 0x7;
        cap->confs[0].pchan = cap->confs[0].rchan = 0x3;
        cap->confs[0].rate = 0x3;
        return 1;
}

/* Frames audiod has taken (playing) or given (recording) so far. */
static uint64_t
position(struct aport_hdl *h, int end)
{
        struct aport *a = h->ap[end];

        if (end == PLAY)
                return ap_written(a) - (ap_frames(a) - ap_fillable(a));
        return ap_written(a) + ap_readable(a);
}

static int
open_ports(struct aport_hdl *h)
{
        struct ap_format f;

        f.encoding = h->par.bps == 2 ? AP_S16 : AP_S32;
        f.rate = h->par.rate;
        for (int e = 0; e < NENDS; e++) {
                int r;

                if (h->ap[e] == NULL)
                        continue;
                f.channels = e == PLAY ? h->par.pchan : h->par.rchan;
                r = e == PLAY ?
                    ap_open(h->ap[e], &f, h->par.bufsz, h->par.round) :
                    ap_record_open(h->ap[e], &f, h->par.bufsz,
                    h->par.round);
                if (r != 0) {
                        DPERROR("sio_aport: opening the port");
                        h->sio.eof = 1;
                        return 0;
                }
        }
        h->opened = 1;
        if (h->ap[PLAY] != NULL)
                aport_setvol(&h->sio, h->vol);
        return 1;
}

static int
aport_start(struct sio_hdl *sh)
{
        struct aport_hdl *h = (struct aport_hdl *)sh;

        if (!h->opened && !open_ports(h))
                return 0;
        h->npart = h->nrpart = h->rpartoff = 0;
        h->moved = 0;
        for (int e = 0; e < NENDS; e++)
                if (h->ap[e] != NULL)
                        h->base[e] = position(h, e);
        h->pending = h->ap[PLAY] != NULL;
        if (h->ap[PLAY] != NULL)
                h->wstart = ap_written(h->ap[PLAY]);
        if (h->ap[REC] != NULL && ap_start(h->ap[REC]) != 0) {
                sh->eof = 1;
                return 0;
        }
        return 1;
}

/* Playing: started if it was waiting to. */
static int
start_play(struct aport_hdl *h)
{
        if (!h->pending)
                return 1;
        h->pending = 0;
        if (ap_start(h->ap[PLAY]) != 0) {
                h->sio.eof = 1;
                return 0;
        }
        return 1;
}

static int
aport_stop(struct sio_hdl *sh)
{
        struct aport_hdl *h = (struct aport_hdl *)sh;

        /* What is written, played; a partial frame is dropped. */
        if (h->ap[PLAY] != NULL &&
            (!h->pending || ap_written(h->ap[PLAY]) > h->wstart)) {
                if (!start_play(h) || ap_drain(h->ap[PLAY]) != 0) {
                        sh->eof = 1;
                        return 0;
                }
        }
        h->pending = 0;
        if (h->ap[REC] != NULL && ap_stop(h->ap[REC]) != 0) {
                sh->eof = 1;
                return 0;
        }
        return 1;
}

static int
aport_flush(struct sio_hdl *sh)
{
        struct aport_hdl *h = (struct aport_hdl *)sh;

        if (h->ap[PLAY] != NULL && ap_flush(h->ap[PLAY]) != 0) {
                sh->eof = 1;
                return 0;
        }
        h->pending = 0;
        if (h->ap[REC] != NULL && ap_stop(h->ap[REC]) != 0) {
                sh->eof = 1;
                return 0;
        }
        return 1;
}

static size_t
aport_write(struct sio_hdl *sh, const void *buf, size_t len)
{
        struct aport_hdl *h = (struct aport_hdl *)sh;
        struct aport *a = h->ap[PLAY];
        const unsigned char *p = buf;
        unsigned int fb = framebytes(h, PLAY);
        size_t done = 0;
        uint32_t n, w;

        if (h->npart > 0) {
                size_t k = fb - h->npart;

                if (k > len)
                        k = len;
                memcpy(h->part + h->npart, p, k);
                h->npart += (unsigned int)k;
                done = k;
                if (h->npart < fb)
                        return done;
                if (ap_write(a, h->part, 1) == 0) {
                        h->npart -= (unsigned int)k;
                        return 0;
                }
                h->npart = 0;
        }
        n = (uint32_t)((len - done) / fb);
        w = n > 0 ? ap_write(a, p + done, n) : 0;
        done += (size_t)w * fb;
        if (w == n && len - done < fb) {
                h->npart = (unsigned int)(len - done);
                memcpy(h->part, p + done, h->npart);
                done = len;
        }
        if (h->pending && ap_fillable(a) == 0 && !start_play(h))
                return 0;
        return done;
}

static size_t
aport_read(struct sio_hdl *sh, void *buf, size_t len)
{
        struct aport_hdl *h = (struct aport_hdl *)sh;
        struct aport *a = h->ap[REC];
        unsigned char *p = buf;
        unsigned int fb = framebytes(h, REC);
        size_t done = 0;
        uint32_t n, r;

        if (h->nrpart > 0) {
                size_t k = h->nrpart < len ? h->nrpart : len;

                memcpy(p, h->rpart + h->rpartoff, k);
                h->rpartoff += (unsigned int)k;
                h->nrpart -= (unsigned int)k;
                return k;
        }
        n = (uint32_t)(len / fb);
        r = n > 0 ? ap_read(a, p, n) : 0;
        done = (size_t)r * fb;
        if (r == n && len - done > 0 && ap_read(a, h->rpart, 1) == 1) {
                size_t k = len - done;

                memcpy(p + done, h->rpart, k);
                h->rpartoff = (unsigned int)k;
                h->nrpart = fb - (unsigned int)k;
                done = len;
        }
        return done;
}

static int
aport_nfds(struct sio_hdl *sh)
{
        struct aport_hdl *h = (struct aport_hdl *)sh;

        return (h->ap[PLAY] != NULL) + (h->ap[REC] != NULL);
}

/* What is ready now, without waiting for audiod. */
static int
ready(struct aport_hdl *h)
{
        int ev = 0;

        if (h->ap[PLAY] != NULL && ap_fillable(h->ap[PLAY]) > 0)
                ev |= POLLOUT;
        if (h->ap[REC] != NULL && (ap_readable(h->ap[REC]) > 0 ||
            h->nrpart > 0))
                ev |= POLLIN;
        return ev;
}

static int
aport_pollfd(struct sio_hdl *sh, struct pollfd *pfd, int events)
{
        struct aport_hdl *h = (struct aport_hdl *)sh;
        int n = 0, now = ready(h) & events;

        for (int e = 0; e < NENDS; e++) {
                if (h->ap[e] == NULL)
                        continue;
                pfd[n].fd = ap_fd(h->ap[e]);
                /* audiod's messages; and, if ready now, no wait. */
                pfd[n].events = POLLIN | (now ? POLLOUT : 0);
                pfd[n].revents = 0;
                n++;
        }
        return n;
}

static int
aport_revents(struct sio_hdl *sh, struct pollfd *pfd)
{
        struct aport_hdl *h = (struct aport_hdl *)sh;
        int clock = h->ap[PLAY] != NULL ? PLAY : REC;
        uint64_t pos;

        (void)pfd;
        for (int e = 0; e < NENDS; e++) {
                struct ap_event ev;
                int r;

                if (h->ap[e] == NULL)
                        continue;
                while ((r = ap_event(h->ap[e], &ev, 0)) == 1)
                        ;
                if (r < 0) {
                        DPERROR("sio_aport: audiod");
                        sh->eof = 1;
                        return POLLHUP;
                }
        }
        if (!sh->started)
                return 0;
        if (clock == REC || !h->pending) {
                pos = position(h, clock) - h->base[clock];
                if (pos > h->moved) {
                        int delta = (int)(pos - h->moved);

                        h->moved = pos;
                        _sio_onmove_cb(sh, delta);
                }
        }
        return ready(h);
}

static int
aport_setvol(struct sio_hdl *sh, unsigned int vol)
{
        struct aport_hdl *h = (struct aport_hdl *)sh;
        double db;

        if (vol > SIO_MAXVOL)
                vol = SIO_MAXVOL;
        h->vol = vol;
        if (!h->opened || h->ap[PLAY] == NULL)
                return 1;
        if (vol == 0)
                return ap_setvol(h->ap[PLAY], 0, 1) == 0;
        db = 2000.0 * log10((double)vol / SIO_MAXVOL);
        return ap_setvol(h->ap[PLAY], (int32_t)db, 0) == 0;
}

static void
aport_getvol(struct sio_hdl *sh)
{
        struct aport_hdl *h = (struct aport_hdl *)sh;

        _sio_onvol_cb(sh, h->vol);
}

/* sndio.h's raw-device calls: there are no raw devices. */
int
sio_sun_getfd(const char *str, unsigned int mode, int nbio)
{
        (void)str;
        (void)mode;
        (void)nbio;
        errno = ENODEV;
        return -1;
}

struct sio_hdl *
sio_sun_fdopen(int fd, unsigned int mode, int nbio)
{
        (void)fd;
        (void)mode;
        (void)nbio;
        return NULL;
}

int
mio_rmidi_getfd(const char *str, unsigned int mode, int nbio)
{
        (void)str;
        (void)mode;
        (void)nbio;
        errno = ENODEV;
        return -1;
}

struct mio_hdl *
mio_rmidi_fdopen(int fd, unsigned int mode, int nbio)
{
        (void)fd;
        (void)mode;
        (void)nbio;
        return NULL;
}

int
sioctl_sun_getfd(const char *str, unsigned int mode, int nbio)
{
        (void)str;
        (void)mode;
        (void)nbio;
        errno = ENODEV;
        return -1;
}

struct sioctl_hdl *
sioctl_sun_fdopen(int fd, unsigned int mode, int nbio)
{
        (void)fd;
        (void)mode;
        (void)nbio;
        return NULL;
}
