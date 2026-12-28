/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * audiod: the audio server. It plays its clients' ports, mixed, on one
 * of the devices (/dev/audio/N), and sets the devices' levels; the
 * protocol is aport_proto.h's.
 *
 * Started as root, it keeps a helper process that is root still and
 * does one thing, opening a device unit for it (the nodes are root's),
 * and itself runs as _audio, in one poll loop: the device's periods,
 * the listening socket, and the clients.
 *
 * The device: the one a client chose (AP_SETDEVICE), by its name, else
 * the first that opens with 48 kHz stereo, opened when a port starts
 * and closed once none has played for IDLE_MS, so that others may have
 * it. It is kept a ring ahead: at each period the mix fills the ring up
 * to the device's position, in chunks of a period. When it goes
 * (unplugged), the next is tried, and again each second while ports
 * play. While another plays, the chosen one is looked for each second,
 * and taken up when it comes (plugged in, or let go by another).
 *
 * Recording: a capture device (AUDIO_CAPTURE), chosen apart from the
 * playing one, else the first, opened when a recording port starts and
 * closed once none has recorded for IDLE_MS. At each of its periods
 * the frames it has put in its ring go, as floats, to each recording
 * port: resampled to 44.1 kHz if the port is, into the port's encoding,
 * into its ring as far as there is room. Opening a recording port is
 * for root and the group AP_GROUP, by the peer's credentials.
 *
 * The state, kept across restarts in STATEFILE: the devices chosen, and
 * each device's level as last set, all by the device's name.
 *
 * A port's ring is the client's to write as it likes, but not to
 * shrink: tmpfs refuses to cut a file that is mapped (ETXTBSY), so the
 * server's mapping stays whole. Its indexes are checked at each use.
 */

#define _DEFAULT_SOURCE
#define _GNU_SOURCE                     /* struct ucred */

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include "../../../sys/sys/audioio.h"
#include "../../lib/libaport/aport_proto.h"
#include "audiod.h"

#define AUDIOD_USER     "_audio"
#define PIDFILE         "/var/run/audiod.pid"
#define NUNITS          8               /* /dev/audio/0 to 7 */
#define MAXCLIENTS      32
#define PERIOD          480             /* frames: 10 ms */
#define PERIODS         4
#define CHUNK           PERIOD          /* frames mixed at a time */
#define CPERIODS        8               /* a capture ring's: 80 ms */
#define IDLE_MS         2000
#define RETRY_MS        1000
#define SOFT_VOLMIN     (-9600)         /* a level done by the mix */
#define SOFT_VOLSTEP    50
#define STATEDIR        "/var/db/audiod"
#define STATEFILE       STATEDIR "/state"
#define NSAVED          16
#define NAMELEN         32              /* audio_info's ai_name */

/* What is known of a unit, from its last open. */
struct unit {
        int             known;          /* info, below, is */
        int             busy;           /* another had it, last asked */
        struct audio_info info;
        struct audio_volume vol;        /* its level, as set or found */
        int             volset;         /* by a client: put on each open */
};

enum { P_STOPPED, P_PLAYING, P_DRAINING };

struct client;

struct port {
        struct client   *c;
        struct ap_ring  *ring;
        uint8_t         *data;
        size_t          size;
        uint32_t        frames, framebytes;
        uint32_t        encoding, rate, channels;
        int             state;
        uint64_t        rd;             /* r_read, ours: never read back */
        uint64_t        dropped;
        uint32_t        seq;
        int             indrop;         /* in a dropout */
        int             woken;
        uint64_t        wakewrite;      /* r_write at the wake */
        float           gain;
        int             rec;            /* it records */
        struct rs       rs;
        struct rd       dn;             /* a recording's, to 44.1 kHz */
};

struct client {
        int             fd;
        int             hello;
        int             dead;
        struct port     *port;
        size_t          inlen;
        uint8_t         in[sizeof(struct ap_hdr) + AP_MAXBODY];
};

static struct unit units[NUNITS];
static struct client *clients[MAXCLIENTS];
static int helper = -1;                 /* the root helper's socket */
static int lsock = -1;
static char prefer[NAMELEN];            /* AP_SETDEVICE's; "": none */
static char recprefer[NAMELEN];         /* a capture device's */
static const char *statepath = STATEFILE;
static unsigned int present;            /* units whose node was there */
static int64_t watchat;                 /* ms; when to look for prefer */

/* A device's level, kept by its name. */
struct saved {
        char            name[NAMELEN];
        struct audio_volume vol;
};
static struct saved saved[NSAVED];
static unsigned int nsaved;
static int debug;

/* The device open, if dfd >= 0. */
static int dfd = -1;
static int dunit = -1;
static uint8_t *dring;
static size_t dringbytes;
static uint32_t dframes;                /* the ring's */
static uint32_t dbpf;                   /* bytes a frame */
static int ds32;                        /* S32LE, else S16LE */
static uint64_t wpos;                   /* frames mixed into the ring */
static struct audio_pos dpos;           /* the last position */
static float dgain = 1;                 /* the level, if done by the mix */
static int64_t idlesince;               /* ms; 0: a port plays */
static int64_t retryat;                 /* ms; when to look for a device */
static unsigned int shmseq;

static float mixbuf[2 * CHUNK];
static float inbuf[2 * (CHUNK + 2)];

/* The capture device open, if cfd >= 0. */
static int cfd = -1;
static int cunit = -1;
static uint8_t *cring;
static size_t cringbytes;
static uint32_t cframes;
static uint32_t cbpf;
static int cs32;
static uint64_t crpos;                  /* frames taken from its ring */
static struct audio_pos cpos;
static float cgain = 1;
static int64_t cidlesince;
static int64_t cretryat;

static float capbuf[2 * CHUNK];
static float recbuf[2 * (CHUNK * RD_L / RD_M + 2)];


static int64_t
now_ms(void)
{
        struct timespec ts;

        clock_gettime(CLOCK_MONOTONIC, &ts);
        return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* --- The helper: root's, opening units. --- */

static void
helper_main(int s)
{
        for (;;) {
                uint32_t u;
                char path[32];
                int fd = -1, err = 0;

                if (read(s, &u, sizeof(u)) != (ssize_t)sizeof(u))
                        _exit(0);
                if (u < NUNITS) {
                        snprintf(path, sizeof(path), "/dev/audio/%u", u);
                        if ((fd = open(path, O_RDWR | O_CLOEXEC)) < 0)
                                err = errno;
                } else
                        err = EINVAL;
                if (ap_send(s, 0, 0, err, NULL, 0, fd, 0) != 0)
                        _exit(1);
                if (fd >= 0)
                        close(fd);
        }
}

static int
helper_start(void)
{
        int sv[2];
        pid_t pid;

        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
                return -1;
        if ((pid = fork()) < 0)
                return -1;
        if (pid == 0) {
                close(sv[0]);
                if (lsock >= 0)
                        close(lsock);
                helper_main(sv[1]);
        }
        close(sv[1]);
        helper = sv[0];
        return 0;
}

/* The unit opened by the helper: a descriptor, or -1 with errno. */
static int
unit_open(unsigned int u)
{
        uint32_t w = u;
        struct ap_hdr h;
        int fd;

        if (write(helper, &w, sizeof(w)) != (ssize_t)sizeof(w) ||
            ap_recv(helper, &h, NULL, 0, &fd) != 0) {
                syslog(LOG_ERR, "the helper is gone");
                exit(1);
        }
        if (h.h_error != 0) {
                if (fd >= 0)
                        close(fd);
                errno = h.h_error;
                return -1;
        }
        return fd;
}

/* --- The state kept across restarts. --- */

static struct saved *
saved_find(const char *name)
{
        for (unsigned int i = 0; i < nsaved; i++)
                if (strcmp(saved[i].name, name) == 0)
                        return &saved[i];
        return NULL;
}

/* A name of one word, as the state file holds it. */
static int
name_ok(const char *name)
{
        if (*name == '\0' || strlen(name) >= NAMELEN)
                return 0;
        for (; *name != '\0'; name++)
                if (*name <= ' ' || *name > '~')
                        return 0;
        return 1;
}

static void
state_load(void)
{
        char line[128], name[NAMELEN];
        int level, mute;
        FILE *f;

        if (statepath == NULL || (f = fopen(statepath, "r")) == NULL)
                return;
        while (fgets(line, sizeof(line), f) != NULL) {
                if (sscanf(line, "device %31s", name) == 1 && name_ok(name))
                        memcpy(prefer, name, sizeof(prefer));
                else if (sscanf(line, "record %31s", name) == 1 &&
                    name_ok(name))
                        memcpy(recprefer, name, sizeof(recprefer));
                else if (sscanf(line, "level %31s %d %d", name, &level,
                    &mute) == 3 && name_ok(name) && nsaved < NSAVED &&
                    saved_find(name) == NULL) {
                        memcpy(saved[nsaved].name, name, NAMELEN);
                        saved[nsaved].vol.av_level = level;
                        saved[nsaved++].vol.av_mute = mute != 0;
                }
        }
        fclose(f);
}

/* Written whole to a new file, then renamed over the old. */
static void
state_save(void)
{
        char tmp[PATH_MAX];
        FILE *f;
        int bad;

        if (statepath == NULL)
                return;
        if ((size_t)snprintf(tmp, sizeof(tmp), "%s.new", statepath) >=
            sizeof(tmp) || (f = fopen(tmp, "w")) == NULL) {
                syslog(LOG_WARNING, "%s: %m", statepath);
                return;
        }
        fprintf(f, "# audiod's state: the devices chosen, and the levels "
            "(hundredths of a dB, muted).\n");
        if (prefer[0] != '\0')
                fprintf(f, "device %s\n", prefer);
        if (recprefer[0] != '\0')
                fprintf(f, "record %s\n", recprefer);
        for (unsigned int i = 0; i < nsaved; i++)
                fprintf(f, "level %s %d %d\n", saved[i].name,
                    (int)saved[i].vol.av_level, (int)saved[i].vol.av_mute);
        bad = fflush(f) != 0 || fsync(fileno(f)) != 0;
        if (fclose(f) != 0 || bad || rename(tmp, statepath) != 0) {
                syslog(LOG_WARNING, "%s: %m", statepath);
                (void)unlink(tmp);
        }
}

/* The levels a unit may be set to: its hardware's, else the mix's. */
static void
unit_range(const struct unit *un, int32_t *lo, int32_t *hi)
{
        if ((un->info.ai_flags & AUDIO_HASVOL) != 0) {
                *lo = un->info.ai_volmin;
                *hi = un->info.ai_volmax;
        } else {
                *lo = SOFT_VOLMIN;
                *hi = 0;
        }
}

static int32_t
clamp(int32_t v, int32_t lo, int32_t hi)
{
        return v < lo ? lo : v > hi ? hi : v;
}

/* What a unit is, from an open descriptor. */
static int
unit_learn(unsigned int u, int fd)
{
        struct unit *un = &units[u];
        struct audio_info ai;
        struct audio_volume v = { 0, 0 };
        const struct saved *s;

        if (ioctl(fd, AUDIO_GETINFO, &ai) != 0)
                return errno;
        if (!un->known || strncmp(ai.ai_name, un->info.ai_name,
            sizeof(ai.ai_name)) != 0)
                un->volset = 0;         /* another device on the unit */
        un->info = ai;
        un->info.ai_name[sizeof(un->info.ai_name) - 1] = '\0';
        un->known = 1;
        un->busy = 0;
        if (!un->volset && (s = saved_find(un->info.ai_name)) != NULL) {
                int32_t lo, hi;

                unit_range(un, &lo, &hi);
                un->vol.av_level = clamp(s->vol.av_level, lo, hi);
                un->vol.av_mute = s->vol.av_mute;
                un->volset = 1;
        }
        if (!un->volset) {
                if ((ai.ai_flags & AUDIO_HASVOL) != 0)
                        (void)ioctl(fd, AUDIO_GETVOL, &v);
                un->vol = v;
        }
        return 0;
}

/*
 * What a unit is, opening it if it is not the one playing: 0, ENOENT
 * (there is none), EBUSY (another has it; what was known is kept).
 */
static int
unit_probe(unsigned int u)
{
        int fd, err;

        if ((int)u == dunit || (int)u == cunit)
                return 0;
        if ((fd = unit_open(u)) < 0) {
                err = errno;
                if (err == EBUSY)
                        units[u].busy = 1;
                else
                        units[u].known = 0;
                return err;
        }
        err = unit_learn(u, fd);
        close(fd);
        return err;
}

/* The mix's own share of a unit's level. */
static float
unit_softgain(const struct unit *un)
{
        if ((un->info.ai_flags & AUDIO_HASVOL) == 0)
                return mix_gain(un->vol.av_level, un->vol.av_mute);
        if (un->vol.av_mute && (un->info.ai_flags & AUDIO_HASMUTE) == 0)
                return 0;
        return 1;
}

/* The unit's level on its hardware, if it has one. */
static int
unit_setvol(const struct unit *un, int fd)
{
        struct audio_volume v = un->vol;

        if ((un->info.ai_flags & AUDIO_HASVOL) == 0)
                return 0;
        if ((un->info.ai_flags & AUDIO_HASMUTE) == 0)
                v.av_mute = 0;
        return ioctl(fd, AUDIO_SETVOL, &v) != 0 ? errno : 0;
}

/* --- Ports. --- */

static void client_kill(struct client *);

static int
port_send(struct port *p, uint32_t type, const void *body, size_t len)
{
        struct client *c = p->c;

        if (c->dead)
                return -1;
        if (ap_send(c->fd, type, 0, 0, body, len, -1, MSG_DONTWAIT) != 0) {
                client_kill(c);
                return -1;
        }
        return 0;
}

/* When device frame f is (or was) heard, CLOCK_MONOTONIC ns. */
static int64_t
heard(uint64_t f)
{
        int64_t d = (int64_t)(f - dpos.ap_frames) + dpos.ap_delay;

        return dpos.ap_time + d * 1000000000 / MIX_RATE;
}

/* The server's fields of the ring, from ours. */
static void
port_publish(struct port *p, uint64_t tframe, int64_t ttime)
{
        struct ap_ring *r = p->ring;

        __atomic_store_n(&r->r_seq, ++p->seq, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        r->r_tframe = tframe;
        r->r_ttime = ttime;
        r->r_dropped = p->dropped;
        __atomic_store_n(&r->r_seq, ++p->seq, __ATOMIC_RELEASE);
        __atomic_store_n(&r->r_read, p->rd, __ATOMIC_RELEASE);
}

/* inbuf's frames for the resampler, and silence past them. */
struct fetch {
        uint32_t        i, n;
};

static int
fetch_in(void *arg, float *l, float *r)
{
        struct fetch *f = arg;

        if (f->i >= f->n) {
                *l = *r = 0;
                return 0;
        }
        *l = inbuf[2 * f->i];
        *r = inbuf[2 * f->i + 1];
        f->i++;
        return 1;
}

/* The port's next n frames at 48 kHz, added to mixbuf. */
static void
port_mix(struct port *p, uint32_t n)
{
        uint32_t want, take = 0, fill, fp;
        uint64_t w;

        want = p->rate == MIX_RATE ? n : rs_inputs(&p->rs, n);
        w = __atomic_load_n(&p->ring->r_write, __ATOMIC_ACQUIRE);
        fp = p->ring->r_fillpoint;
        if (w >= p->rd && w - p->rd <= p->frames)
                take = w - p->rd < want ? (uint32_t)(w - p->rd) : want;
        for (uint32_t i = 0; i < take; i++) {
                uint64_t idx = (p->rd + i) % p->frames;

                mix_decode(p->data + idx * p->framebytes, p->encoding,
                    p->channels, &inbuf[2 * i], &inbuf[2 * i + 1]);
        }

        if (p->rate == MIX_RATE) {
                for (uint32_t i = 0; i < take; i++) {
                        mixbuf[2 * i] += inbuf[2 * i] * p->gain;
                        mixbuf[2 * i + 1] += inbuf[2 * i + 1] * p->gain;
                }
        } else {
                struct fetch f = { 0, take };

                rs_run(&p->rs, mixbuf, n, p->gain, fetch_in, &f);
        }
        p->rd += take;

        if (take < want && p->state == P_DRAINING) {
                p->state = P_STOPPED;
                port_publish(p, p->rd, heard(wpos + n));
                (void)port_send(p, AP_EV_DRAINED, NULL, 0);
                return;
        }
        if (take < want) {
                p->dropped += want - take;
                if (!p->indrop) {
                        struct ap_dropout d;

                        p->indrop = 1;
                        d.total = p->dropped;
                        d.frame = p->rd;
                        d.time = heard(wpos + (uint64_t)take * MIX_RATE /
                            p->rate);
                        port_publish(p, p->rd, d.time);
                        if (port_send(p, AP_EV_DROPOUT, &d, sizeof(d)) != 0)
                                return;
                }
        } else
                p->indrop = 0;

        /* Frame rd is heard at the chunk's end, less the filter's delay. */
        port_publish(p, p->rate == MIX_RATE || p->rd < RS_TAPS / 2 ? p->rd :
            p->rd - RS_TAPS / 2, heard(wpos + n));
        if (p->c->dead || p->state != P_PLAYING)
                return;
        if (fp == 0 || fp > p->frames)
                fp = p->frames / 2;
        fill = w >= p->rd && w - p->rd <= p->frames ?
            p->frames - (uint32_t)(w - p->rd) : 0;
        if (fill >= fp && (!p->woken || w != p->wakewrite)) {
                p->woken = 1;
                p->wakewrite = w;
                (void)port_send(p, AP_EV_WAKE, NULL, 0);
        }
}

static int
ports_active(void)
{
        for (int i = 0; i < MAXCLIENTS; i++)
                if (clients[i] != NULL && !clients[i]->dead &&
                    clients[i]->port != NULL && !clients[i]->port->rec &&
                    clients[i]->port->state != P_STOPPED)
                        return 1;
        return 0;
}

static int
recs_active(void)
{
        for (int i = 0; i < MAXCLIENTS; i++)
                if (clients[i] != NULL && !clients[i]->dead &&
                    clients[i]->port != NULL && clients[i]->port->rec &&
                    clients[i]->port->state != P_STOPPED)
                        return 1;
        return 0;
}

/* --- The device. --- */

/* The ring mixed up to frame target. */
static void
dev_mix_to(uint64_t target)
{
        while (wpos < target && dfd >= 0) {
                uint32_t off = (uint32_t)(wpos % dframes);
                uint64_t n = target - wpos;

                if (n > CHUNK)
                        n = CHUNK;
                if (n > dframes - off)
                        n = dframes - off;
                memset(mixbuf, 0, sizeof(mixbuf));
                for (int i = 0; i < MAXCLIENTS; i++) {
                        struct client *c = clients[i];

                        if (c != NULL && !c->dead && c->port != NULL &&
                            !c->port->rec && c->port->state != P_STOPPED)
                                port_mix(c->port, (uint32_t)n);
                }
                if (ds32)
                        mix_encode_s32(mixbuf,
                            (int32_t *)(void *)(dring + (size_t)off * dbpf),
                            (uint32_t)n, dgain);
                else
                        mix_encode_s16(mixbuf,
                            (int16_t *)(void *)(dring + (size_t)off * dbpf),
                            (uint32_t)n, dgain);
                wpos += n;
        }
}

static void
dev_close(int gone)
{
        if (dfd < 0)
                return;
        if (!gone)
                (void)ioctl(dfd, AUDIO_STOP);
        munmap(dring, dringbytes);
        close(dfd);
        syslog(gone ? LOG_NOTICE : LOG_INFO, "/dev/audio/%d %s", dunit,
            gone ? "gone" : "closed");
        dfd = -1;
        dunit = -1;
        dring = NULL;
}

/* The unit played from now: 0, or an errno value. */
static int
dev_open(unsigned int u)
{
        struct unit *un = &units[u];
        struct audio_params ap;
        uint32_t enc = 0;
        int fd, err;
        void *ring;

        if ((int)u == cunit)
                return ENOTSUP;         /* recording from it */
        if ((fd = unit_open(u)) < 0) {
                err = errno;
                if (err == EBUSY)
                        un->busy = 1;
                else
                        un->known = 0;
                return err;
        }
        if ((err = unit_learn(u, fd)) != 0)
                goto fail;
        err = ENOTSUP;
        if ((un->info.ai_flags & AUDIO_CAPTURE) != 0)
                goto fail;
        for (uint32_t i = 0; i < un->info.ai_nformats && i < 8; i++) {
                const struct audio_format *f = &un->info.ai_formats[i];

                if (f->af_rate != MIX_RATE || f->af_channels != 2)
                        continue;
                if (f->af_encoding == AUDIO_S32LE)
                        enc = AUDIO_S32LE;
                else if (f->af_encoding == AUDIO_S16LE && enc == 0)
                        enc = AUDIO_S16LE;
        }
        err = ENOTSUP;
        if (enc == 0)
                goto fail;
        memset(&ap, 0, sizeof(ap));
        ap.ap_format.af_encoding = enc;
        ap.ap_format.af_rate = MIX_RATE;
        ap.ap_format.af_channels = 2;
        ap.ap_period = PERIOD;
        ap.ap_periods = PERIODS;
        if (ap.ap_periods < un->info.ai_minperiods)
                ap.ap_periods = un->info.ai_minperiods;
        if (ap.ap_periods > un->info.ai_maxperiods)
                ap.ap_periods = un->info.ai_maxperiods;
        if (ioctl(fd, AUDIO_SETPARAMS, &ap) != 0) {
                err = errno;
                goto fail;
        }
        dbpf = enc == AUDIO_S32LE ? 8 : 4;
        dframes = ap.ap_period * ap.ap_periods;
        dringbytes = (size_t)dframes * dbpf;
        ring = mmap(NULL, dringbytes, PROT_READ | PROT_WRITE, MAP_SHARED,
            fd, 0);
        if (ring == MAP_FAILED) {
                err = errno;
                goto fail;
        }
        if ((err = unit_setvol(un, fd)) != 0)
                syslog(LOG_WARNING, "/dev/audio/%u: its level: %s", u,
                    strerror(err));
        dfd = fd;
        dunit = (int)u;
        dring = ring;
        ds32 = enc == AUDIO_S32LE;
        dgain = unit_softgain(un);
        wpos = 0;
        memset(&dpos, 0, sizeof(dpos));
        dpos.ap_time = (int64_t)now_ms() * 1000000;
        dev_mix_to(dframes);            /* the whole ring, then go */
        if (ioctl(fd, AUDIO_START) != 0) {
                err = errno;
                dev_close(0);
                return err;
        }
        syslog(LOG_INFO, "/dev/audio/%u: %s, %u-bit, %u frames ahead", u,
            un->info.ai_name, ds32 ? 32 : 16, dframes);
        return 0;
fail:
        close(fd);
        return err;
}

/* The units whose nodes are there. */
static unsigned int
units_present(void)
{
        unsigned int mask = 0;

        for (unsigned int u = 0; u < NUNITS; u++) {
                char path[32];
                struct stat st;

                snprintf(path, sizeof(path), "/dev/audio/%u", u);
                if (stat(path, &st) == 0)
                        mask |= 1u << u;
        }
        return mask;
}

static int
is_prefer(unsigned int u)
{
        return prefer[0] != '\0' && units[u].known &&
            strcmp(units[u].info.ai_name, prefer) == 0;
}

/* A device for the ports that play: the chosen one, else the first. */
static int
dev_need(void)
{
        if (dfd >= 0)
                return 0;
        present = units_present();
        watchat = now_ms() + RETRY_MS;
        if (prefer[0] != '\0')
                for (unsigned int u = 0; u < NUNITS; u++)
                        if ((present & 1u << u) != 0 && unit_probe(u) == 0 &&
                            is_prefer(u) && dev_open(u) == 0)
                                return 0;
        for (unsigned int u = 0; u < NUNITS; u++)
                if (dev_open(u) == 0)
                        return 0;
        retryat = now_ms() + RETRY_MS;
        return ENODEV;
}

/* From the device playing over to unit u: 0, or an errno value. */
static int
dev_switch(unsigned int u)
{
        int err, old = dunit;

        dev_close(0);
        if ((err = dev_open(u)) != 0 && (old < 0 ||
            dev_open((unsigned int)old) != 0))
                (void)dev_need();
        return err;
}

/*
 * While another plays: the chosen device, if it has come (a node new
 * since the last look) or is free again (one known to be it).
 */
static void
dev_watch(void)
{
        unsigned int now = units_present();

        watchat = now_ms() + RETRY_MS;
        for (unsigned int u = 0; u < NUNITS; u++) {
                unsigned int bit = 1u << u;
                int fd, err;

                if ((now & bit) == 0) {
                        units[u].known = 0;
                        continue;
                }
                if ((int)u == dunit || (int)u == cunit ||
                    ((present & bit) != 0 && !is_prefer(u)))
                        continue;
                if ((fd = unit_open(u)) < 0) {
                        /* Another's: what it is, at the next look. */
                        if (errno == EBUSY && !units[u].known)
                                now &= ~bit;
                        continue;
                }
                err = unit_learn(u, fd);
                close(fd);
                if (err == 0 && is_prefer(u)) {
                        syslog(LOG_INFO, "/dev/audio/%u: %s, chosen, is "
                            "here", u, prefer);
                        present = now;
                        (void)dev_switch(u);
                        return;
                }
        }
        present = now;
}

/* A period ended (or the device went). */
static void
dev_period(short rev)
{
        if ((rev & (POLLHUP | POLLERR | POLLNVAL)) != 0 ||
            ioctl(dfd, AUDIO_GETPOS, &dpos) != 0) {
                dev_close(1);
                if (ports_active())
                        (void)dev_need();
                return;
        }
        if (dpos.ap_frames > wpos) {
                if (debug)
                        syslog(LOG_DEBUG, "late by %llu frames",
                            (unsigned long long)(dpos.ap_frames - wpos));
                wpos = dpos.ap_frames;
        }
        dev_mix_to(dpos.ap_frames + dframes);
}

/* --- Recording. --- */

/* When capture frame f was heard, CLOCK_MONOTONIC ns. */
static int64_t
captured(uint64_t f)
{
        int64_t d = (int64_t)(cpos.ap_frames - f) + cpos.ap_delay;

        return cpos.ap_time - d * 1000000000 / MIX_RATE;
}

/* n frames from the device, first frame f, into the port's ring. */
static void
port_record(struct port *p, const float *in, uint32_t n, uint64_t f)
{
        const float *src = in;
        uint32_t m = n, space = 0, put, fp, filled;
        uint64_t w;
        int64_t when;

        if (p->rate != MIX_RATE) {
                m = rd_run(&p->dn, in, n, recbuf);
                src = recbuf;
        }
        w = __atomic_load_n(&p->ring->r_write, __ATOMIC_ACQUIRE);
        fp = p->ring->r_fillpoint;
        if (p->rd >= w && p->rd - w <= p->frames)
                space = p->frames - (uint32_t)(p->rd - w);
        put = m < space ? m : space;
        for (uint32_t i = 0; i < put; i++)
                mix_put(p->data + ((p->rd + i) % p->frames) * p->framebytes,
                    p->encoding, p->channels, src[2 * i] * p->gain,
                    src[2 * i + 1] * p->gain);
        p->rd += put;
        when = captured(f + n - (p->rate != MIX_RATE ? RD_TAPS / 2 : 0));
        if (put < m) {
                p->dropped += m - put;
                if (!p->indrop) {
                        struct ap_dropout d;

                        p->indrop = 1;
                        d.total = p->dropped;
                        d.frame = p->rd;
                        d.time = when;
                        port_publish(p, p->rd, when);
                        if (port_send(p, AP_EV_DROPOUT, &d, sizeof(d)) != 0)
                                return;
                }
        } else
                p->indrop = 0;
        port_publish(p, p->rd, when);
        if (p->c->dead || p->state != P_PLAYING)
                return;
        if (fp == 0 || fp > p->frames)
                fp = p->frames / 2;
        filled = p->rd >= w && p->rd - w <= p->frames ?
            (uint32_t)(p->rd - w) : 0;
        if (filled >= fp && (!p->woken || w != p->wakewrite)) {
                p->woken = 1;
                p->wakewrite = w;
                (void)port_send(p, AP_EV_WAKE, NULL, 0);
        }
}

static void
cap_close(int gone)
{
        if (cfd < 0)
                return;
        if (!gone)
                (void)ioctl(cfd, AUDIO_STOP);
        munmap(cring, cringbytes);
        close(cfd);
        syslog(gone ? LOG_NOTICE : LOG_INFO, "/dev/audio/%d %s", cunit,
            gone ? "gone" : "closed");
        cfd = -1;
        cunit = -1;
        cring = NULL;
}

/* The unit recorded from now: 0, or an errno value. */
static int
cap_open(unsigned int u)
{
        struct unit *un = &units[u];
        struct audio_params ap;
        uint32_t enc = 0;
        int fd, err;
        void *ring;

        if ((int)u == dunit)
                return ENOTSUP;
        if ((fd = unit_open(u)) < 0) {
                err = errno;
                if (err == EBUSY)
                        un->busy = 1;
                else
                        un->known = 0;
                return err;
        }
        if ((err = unit_learn(u, fd)) != 0)
                goto fail;
        err = ENOTSUP;
        if ((un->info.ai_flags & AUDIO_CAPTURE) == 0)
                goto fail;
        for (uint32_t i = 0; i < un->info.ai_nformats && i < 8; i++) {
                const struct audio_format *af = &un->info.ai_formats[i];

                if (af->af_rate != MIX_RATE || af->af_channels != 2)
                        continue;
                if (af->af_encoding == AUDIO_S32LE)
                        enc = AUDIO_S32LE;
                else if (af->af_encoding == AUDIO_S16LE && enc == 0)
                        enc = AUDIO_S16LE;
        }
        if (enc == 0)
                goto fail;
        memset(&ap, 0, sizeof(ap));
        ap.ap_format.af_encoding = enc;
        ap.ap_format.af_rate = MIX_RATE;
        ap.ap_format.af_channels = 2;
        ap.ap_period = PERIOD;
        ap.ap_periods = CPERIODS;
        if (ap.ap_periods < un->info.ai_minperiods)
                ap.ap_periods = un->info.ai_minperiods;
        if (ap.ap_periods > un->info.ai_maxperiods)
                ap.ap_periods = un->info.ai_maxperiods;
        if (ioctl(fd, AUDIO_SETPARAMS, &ap) != 0) {
                err = errno;
                goto fail;
        }
        cbpf = enc == AUDIO_S32LE ? 8 : 4;
        cframes = ap.ap_period * ap.ap_periods;
        cringbytes = (size_t)cframes * cbpf;
        ring = mmap(NULL, cringbytes, PROT_READ, MAP_SHARED, fd, 0);
        if (ring == MAP_FAILED) {
                err = errno;
                goto fail;
        }
        if ((err = unit_setvol(un, fd)) != 0)
                syslog(LOG_WARNING, "/dev/audio/%u: its level: %s", u,
                    strerror(err));
        cfd = fd;
        cunit = (int)u;
        cring = ring;
        cs32 = enc == AUDIO_S32LE;
        cgain = unit_softgain(un);
        crpos = 0;
        memset(&cpos, 0, sizeof(cpos));
        if (ioctl(fd, AUDIO_START) != 0) {
                err = errno;
                cap_close(0);
                return err;
        }
        syslog(LOG_INFO, "/dev/audio/%u: %s, %u-bit, recording", u,
            un->info.ai_name, cs32 ? 32 : 16);
        return 0;
fail:
        close(fd);
        return err;
}

static int
is_recprefer(unsigned int u)
{
        return recprefer[0] != '\0' && units[u].known &&
            strcmp(units[u].info.ai_name, recprefer) == 0;
}

/* A capture device for the ports that record: the chosen, else the first. */
static int
cap_need(void)
{
        if (cfd >= 0)
                return 0;
        if (recprefer[0] != '\0')
                for (unsigned int u = 0; u < NUNITS; u++)
                        if ((int)u != dunit && unit_probe(u) == 0 &&
                            is_recprefer(u) && cap_open(u) == 0)
                                return 0;
        for (unsigned int u = 0; u < NUNITS; u++)
                if (cap_open(u) == 0)
                        return 0;
        cretryat = now_ms() + RETRY_MS;
        return ENODEV;
}

/* A capture period ended (or the device went): its frames to the ports. */
static void
cap_period(short rev)
{
        uint64_t avail;

        if ((rev & (POLLHUP | POLLERR | POLLNVAL)) != 0 ||
            ioctl(cfd, AUDIO_GETPOS, &cpos) != 0) {
                cap_close(1);
                if (recs_active())
                        (void)cap_need();
                return;
        }
        avail = cpos.ap_frames - crpos;
        if (avail > cframes - PERIOD) {
                /* Late: what the device has written over is lost. */
                if (debug)
                        syslog(LOG_DEBUG, "recording late by %llu frames",
                            (unsigned long long)avail);
                crpos = cpos.ap_frames - (cframes - PERIOD);
        }
        while (crpos < cpos.ap_frames) {
                uint32_t off = (uint32_t)(crpos % cframes);
                uint64_t n = cpos.ap_frames - crpos;

                if (n > CHUNK)
                        n = CHUNK;
                if (n > cframes - off)
                        n = cframes - off;
                for (uint32_t i = 0; i < 2 * n; i++) {
                        const uint8_t *s = cring + (size_t)off * cbpf;

                        if (cs32) {
                                int32_t v;

                                memcpy(&v, s + 4 * i, sizeof(v));
                                capbuf[i] = (float)v / 2147483648.0f * cgain;
                        } else {
                                int16_t v;

                                memcpy(&v, s + 2 * i, sizeof(v));
                                capbuf[i] = v / 32768.0f * cgain;
                        }
                }
                for (int i = 0; i < MAXCLIENTS; i++) {
                        struct client *c = clients[i];

                        if (c != NULL && !c->dead && c->port != NULL &&
                            c->port->rec && c->port->state == P_PLAYING)
                                port_record(c->port, capbuf, (uint32_t)n,
                                    crpos);
                }
                crpos += n;
        }
}

/* May the client record: root, or in the group AP_GROUP. */
static int
may_record(const struct client *c)
{
        struct ucred uc;
        socklen_t len = sizeof(uc);
        struct passwd *pw;
        struct group *gr;
        char name[64] = "";

        if (getsockopt(c->fd, SOL_SOCKET, SO_PEERCRED, &uc, &len) != 0)
                return 0;
        if (uc.uid == 0)
                return 1;
        if ((pw = getpwuid(uc.uid)) != NULL && pw->pw_name != NULL)
                snprintf(name, sizeof(name), "%s", pw->pw_name);
        if ((gr = getgrnam(AP_GROUP)) == NULL)
                return 0;
        if (uc.gid == gr->gr_gid)
                return 1;
        for (char **m = gr->gr_mem; name[0] != '\0' && m != NULL &&
            *m != NULL; m++)
                if (strcmp(*m, name) == 0)
                        return 1;
        return 0;
}

/* --- Clients. --- */

static void
port_free(struct port *p)
{
        munmap(p->ring, p->size);
        free(p);
}

static void
client_kill(struct client *c)
{
        c->dead = 1;
}

static void
client_free(int i)
{
        struct client *c = clients[i];

        if (c->port != NULL)
                port_free(c->port);
        close(c->fd);
        free(c);
        clients[i] = NULL;
}

static int
port_open(struct client *c, const struct ap_open *o, struct ap_opened *out,
    int *fdp, int rec)
{
        const struct ap_format *f = &o->format;
        struct port *p;
        char name[64];
        size_t size, ps = (size_t)sysconf(_SC_PAGESIZE);
        uint32_t fb;
        void *m;
        int fd;

        if (c->port != NULL)
                return EBUSY;
        if (rec && !may_record(c))
                return EACCES;
        if ((f->encoding != AP_S16 && f->encoding != AP_S32 &&
            f->encoding != AP_F32) ||
            (f->rate != 44100 && f->rate != MIX_RATE) ||
            (f->channels != 1 && f->channels != 2) ||
            o->frames < AP_MINFRAMES || o->frames > AP_MAXFRAMES ||
            o->fillpoint > o->frames)
                return EINVAL;
        fb = (f->encoding == AP_S16 ? 2 : 4) * f->channels;
        size = sizeof(struct ap_ring) + (size_t)o->frames * fb;
        size = (size + ps - 1) / ps * ps;
        snprintf(name, sizeof(name), "/audiod-%d-%u", (int)getpid(),
            shmseq++);
        if ((fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600)) < 0)
                return errno;
        (void)shm_unlink(name);
        if (ftruncate(fd, (off_t)size) != 0 ||
            (m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
            0)) == MAP_FAILED) {
                int err = errno;

                close(fd);
                return err;
        }
        if ((p = calloc(1, sizeof(*p))) == NULL) {
                munmap(m, size);
                close(fd);
                return ENOMEM;
        }
        p->c = c;
        p->ring = m;
        p->data = (uint8_t *)m + sizeof(struct ap_ring);
        p->size = size;
        p->frames = o->frames;
        p->framebytes = fb;
        p->encoding = f->encoding;
        p->rate = f->rate;
        p->channels = f->channels;
        p->state = P_STOPPED;
        p->gain = 1;
        p->rec = rec;
        rs_reset(&p->rs);
        rd_reset(&p->dn);
        p->ring->r_magic = AP_RING_MAGIC;
        p->ring->r_version = AP_VERSION;
        p->ring->r_frames = o->frames;
        p->ring->r_framebytes = fb;
        p->ring->r_dataoff = sizeof(struct ap_ring);
        p->ring->r_fillpoint = o->fillpoint != 0 ? o->fillpoint :
            o->frames / 2;
        c->port = p;
        out->frames = o->frames;
        out->framebytes = fb;
        out->size = size;
        *fdp = fd;
        return 0;
}

static void
devices_list(struct ap_devices *d)
{
        memset(d, 0, sizeof(*d));
        for (unsigned int u = 0; u < NUNITS; u++) {
                struct unit *un = &units[u];
                struct ap_device *e;
                int err = unit_probe(u);

                if (err != 0 && !(err == EBUSY && un->known))
                        continue;
                e = &d->dev[d->n++];
                e->unit = u;
                memcpy(e->name, un->info.ai_name, sizeof(e->name));
                e->name[sizeof(e->name) - 1] = '\0';
                if ((int)u == dunit || (int)u == cunit)
                        e->flags |= AP_DEV_CURRENT;
                if ((un->info.ai_flags & AUDIO_CAPTURE) != 0)
                        e->flags |= AP_DEV_CAPTURE;
                if (err == EBUSY)
                        e->flags |= AP_DEV_BUSY;
                if ((un->info.ai_flags & AUDIO_HASVOL) != 0) {
                        e->flags |= AP_DEV_HWVOL;
                        e->volmin = un->info.ai_volmin;
                        e->volmax = un->info.ai_volmax;
                        e->volstep = un->info.ai_volstep;
                } else {
                        e->volmin = SOFT_VOLMIN;
                        e->volmax = 0;
                        e->volstep = SOFT_VOLSTEP;
                }
                e->volume.level = un->vol.av_level;
                e->volume.mute = un->vol.av_mute;
        }
}

static int
device_set(uint32_t u)
{
        int err;

        if (u >= NUNITS)
                return ENODEV;
        if ((err = unit_probe(u)) != 0)
                return err == ENOENT ? ENODEV : err;
        if ((units[u].info.ai_flags & AUDIO_CAPTURE) != 0) {
                if (name_ok(units[u].info.ai_name)) {
                        memcpy(recprefer, units[u].info.ai_name,
                            sizeof(recprefer));
                        state_save();
                }
                if (cfd < 0 || cunit == (int)u)
                        return 0;
                /* Recording: over to it now, if it opens; else stay. */
                {
                        int old = cunit;

                        cap_close(0);
                        if ((err = cap_open(u)) != 0 &&
                            cap_open((unsigned int)old) != 0)
                                (void)cap_need();
                        return err;
                }
        }
        if (name_ok(units[u].info.ai_name)) {
                memcpy(prefer, units[u].info.ai_name, sizeof(prefer));
                state_save();
        }
        if (dfd < 0 || dunit == (int)u)
                return 0;
        /* Playing: over to it now, if it opens; else stay. */
        return dev_switch(u);
}

static int
device_vol(const struct ap_devvol *dv)
{
        struct unit *un;
        int32_t lo, hi;
        int err;

        if (dv->unit >= NUNITS)
                return ENODEV;
        un = &units[dv->unit];
        if ((err = unit_probe(dv->unit)) != 0 &&
            !(err == EBUSY && un->known))
                return err == ENOENT ? ENODEV : err;
        unit_range(un, &lo, &hi);
        un->vol.av_level = clamp(dv->volume.level, lo, hi);
        un->vol.av_mute = dv->volume.mute != 0;
        un->volset = 1;
        if (name_ok(un->info.ai_name)) {
                struct saved *s = saved_find(un->info.ai_name);

                if (s == NULL && nsaved < NSAVED) {
                        s = &saved[nsaved++];
                        memcpy(s->name, un->info.ai_name, NAMELEN);
                }
                if (s != NULL) {
                        s->vol = un->vol;
                        state_save();
                }
        }
        if ((int)dv->unit == dunit) {
                dgain = unit_softgain(un);
                return unit_setvol(un, dfd);
        }
        if ((int)dv->unit == cunit) {
                cgain = unit_softgain(un);
                return unit_setvol(un, cfd);
        }
        return 0;
}

/* One request; the reply is sent here. */
static void
client_request(struct client *c, const struct ap_hdr *h, const void *body)
{
        union {
                struct ap_hello hello;
                struct ap_opened opened;
                struct ap_devices devices;
        } out;
        const void *rbody = NULL;
        size_t rlen = 0, want = 0;
        struct port *p = c->port;
        int err = 0, fd = -1;

        switch (h->h_type) {
        case AP_HELLO: want = sizeof(struct ap_hello); break;
        case AP_OPEN:
        case AP_OPENREC: want = sizeof(struct ap_open); break;
        case AP_SETVOL: want = sizeof(struct ap_volume); break;
        case AP_SETDEVICE: want = sizeof(struct ap_unit); break;
        case AP_DEVVOL: want = sizeof(struct ap_devvol); break;
        default: break;
        }
        if (h->h_len != want) {
                err = EINVAL;
                goto reply;
        }
        if (!c->hello && h->h_type != AP_HELLO) {
                err = EPROTO;
                goto reply;
        }
        switch (h->h_type) {
        case AP_HELLO: {
                const struct ap_hello *hi = body;

                if (hi->version != AP_VERSION) {
                        err = EPROTONOSUPPORT;
                        break;
                }
                c->hello = 1;
                memset(&out.hello, 0, sizeof(out.hello));
                out.hello.version = AP_VERSION;
                rbody = &out.hello;
                rlen = sizeof(out.hello);
                break;
        }
        case AP_OPEN:
        case AP_OPENREC:
                if ((err = port_open(c, body, &out.opened, &fd,
                    h->h_type == AP_OPENREC)) == 0) {
                        rbody = &out.opened;
                        rlen = sizeof(out.opened);
                }
                break;
        case AP_START:
        case AP_DRAIN:
        {
                int was;

                if (p == NULL) {
                        err = EBADF;
                        break;
                }
                if (p->rec) {
                        if (h->h_type == AP_DRAIN) {
                                err = EINVAL;
                                break;
                        }
                        was = p->state;
                        if (was == P_STOPPED) {
                                p->indrop = 0;
                                p->woken = 0;
                                p->state = P_PLAYING;
                        }
                        if ((err = cap_need()) != 0)
                                p->state = was;
                        break;
                }
                /* Playing before the device opens: its first fill. */
                was = p->state;
                if (was == P_STOPPED) {
                        p->indrop = 0;
                        p->woken = 0;
                }
                if (h->h_type == AP_DRAIN)
                        p->state = P_DRAINING;
                else if (was == P_STOPPED)
                        p->state = P_PLAYING;
                if ((err = dev_need()) != 0)
                        p->state = was;
                break;
        }
        case AP_STOP:
                if (p == NULL)
                        err = EBADF;
                else
                        p->state = P_STOPPED;
                break;
        case AP_FLUSH: {
                uint64_t w;

                if (p == NULL) {
                        err = EBADF;
                        break;
                }
                if (p->rec) {
                        err = EINVAL;
                        break;
                }
                if (p->state != P_STOPPED) {
                        err = EBUSY;
                        break;
                }
                w = __atomic_load_n(&p->ring->r_write, __ATOMIC_ACQUIRE);
                if (w < p->rd || w - p->rd > p->frames) {
                        err = EINVAL;
                        break;
                }
                p->rd = w;
                rs_reset(&p->rs);
                port_publish(p, p->rd, 0);
                break;
        }
        case AP_SETVOL: {
                const struct ap_volume *v = body;

                if (p == NULL)
                        err = EBADF;
                else if (v->level > 0)
                        err = EINVAL;
                else
                        p->gain = mix_gain(v->level, v->mute);
                break;
        }
        case AP_DEVICES:
                devices_list(&out.devices);
                rbody = &out.devices;
                rlen = sizeof(out.devices);
                break;
        case AP_SETDEVICE:
                err = device_set(((const struct ap_unit *)body)->unit);
                break;
        case AP_DEVVOL:
                err = device_vol(body);
                break;
        default:
                err = EINVAL;
                break;
        }
reply:
        if (c->dead) {
                if (fd >= 0)
                        close(fd);
                return;
        }
        if (ap_send(c->fd, h->h_type, h->h_seq, err, err == 0 ? rbody : NULL,
            err == 0 ? rlen : 0, fd, MSG_DONTWAIT) != 0)
                client_kill(c);
        if (fd >= 0)
                close(fd);
}

/* What the client has sent; whole messages handled. */
static void
client_input(struct client *c)
{
        union {
                struct cmsghdr  c;
                char            b[CMSG_SPACE(4 * sizeof(int))];
        } u;
        struct iovec iov = { c->in + c->inlen, sizeof(c->in) - c->inlen };
        struct msghdr m;
        struct cmsghdr *cm;
        ssize_t n;

        memset(&m, 0, sizeof(m));
        m.msg_iov = &iov;
        m.msg_iovlen = 1;
        m.msg_control = u.b;
        m.msg_controllen = sizeof(u.b);
        n = recvmsg(c->fd, &m, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        /* Descriptors are not for us: put down. */
        for (cm = CMSG_FIRSTHDR(&m); n >= 0 && cm != NULL;
            cm = CMSG_NXTHDR(&m, cm))
                if (cm->cmsg_level == SOL_SOCKET &&
                    cm->cmsg_type == SCM_RIGHTS)
                        for (size_t i = 0; CMSG_LEN((i + 1) * sizeof(int)) <=
                            cm->cmsg_len; i++) {
                                int fd;

                                memcpy(&fd, CMSG_DATA(cm) + i * sizeof(int),
                                    sizeof(fd));
                                close(fd);
                        }
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
                return;
        if (n <= 0) {
                client_kill(c);
                return;
        }
        c->inlen += (size_t)n;
        while (!c->dead && c->inlen >= sizeof(struct ap_hdr)) {
                struct ap_hdr h;
                size_t len;

                memcpy(&h, c->in, sizeof(h));
                if (h.h_len > AP_MAXBODY) {
                        client_kill(c);
                        return;
                }
                len = sizeof(h) + h.h_len;
                if (c->inlen < len)
                        break;
                client_request(c, &h, c->in + sizeof(h));
                memmove(c->in, c->in + len, c->inlen - len);
                c->inlen -= len;
        }
}

static void
client_accept(void)
{
        struct client *c;
        int fd, i;

        if ((fd = accept(lsock, NULL, NULL)) < 0)
                return;
        for (i = 0; i < MAXCLIENTS && clients[i] != NULL; i++)
                ;
        if (i == MAXCLIENTS || fcntl(fd, F_SETFD, FD_CLOEXEC) != 0 ||
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) != 0 ||
            (c = calloc(1, sizeof(*c))) == NULL) {
                close(fd);
                return;
        }
        c->fd = fd;
        clients[i] = c;
}

/* --- Setting up, and the loop. --- */

static int
listen_on(const char *path)
{
        struct sockaddr_un sa;
        int s;

        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        if (strlen(path) >= sizeof(sa.sun_path)) {
                errno = ENAMETOOLONG;
                return -1;
        }
        strcpy(sa.sun_path, path);
        (void)unlink(path);
        if ((s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
                return -1;
        if (bind(s, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
            chmod(path, 0666) != 0 || listen(s, 16) != 0 ||
            fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK) != 0) {
                int e = errno;

                close(s);
                errno = e;
                return -1;
        }
        return s;
}

/* The sooner of two poll timeouts (-1: none). */
static int
soonest(int a, int b)
{
        return a < 0 || (b >= 0 && b < a) ? b : a;
}

static void
usage(void)
{
        fprintf(stderr, "usage: audiod [-d] [-f state] [-s socket]\n");
        exit(2);
}

int
main(int argc, char **argv)
{
        const char *path = AP_SOCKET;
        struct passwd *pw;
        FILE *pf;
        int ch;

        while ((ch = getopt(argc, argv, "df:s:")) != -1) {
                switch (ch) {
                case 'd':
                        debug = 1;
                        break;
                case 'f':
                        statepath = *optarg != '\0' ? optarg : NULL;
                        break;
                case 's':
                        path = optarg;
                        break;
                default:
                        usage();
                }
        }
        if (optind != argc)
                usage();
        openlog("audiod", LOG_PID | (debug ? LOG_PERROR : 0), LOG_DAEMON);
        if (geteuid() != 0) {
                fprintf(stderr, "audiod: must be started as root\n");
                return 1;
        }
        if ((pw = getpwnam(AUDIOD_USER)) == NULL) {
                fprintf(stderr, "audiod: no user %s\n", AUDIOD_USER);
                return 1;
        }
        if ((lsock = listen_on(path)) < 0) {
                fprintf(stderr, "audiod: %s: %s\n", path, strerror(errno));
                return 1;
        }
        if (!debug && daemon(0, 0) != 0) {
                fprintf(stderr, "audiod: daemon: %s\n", strerror(errno));
                return 1;
        }
        signal(SIGPIPE, SIG_IGN);
        if (helper_start() != 0) {
                syslog(LOG_ERR, "the helper: %m");
                return 1;
        }
        /* The state's directory, _audio's (if it is the usual one). */
        if (statepath != NULL && strcmp(statepath, STATEFILE) == 0 &&
            ((mkdir(STATEDIR, 0755) != 0 && errno != EEXIST) ||
            chown(STATEDIR, pw->pw_uid, pw->pw_gid) != 0))
                syslog(LOG_WARNING, "%s: %m", STATEDIR);
        if (!debug && (pf = fopen(PIDFILE, "w")) != NULL) {
                fprintf(pf, "%d\n", (int)getpid());
                fclose(pf);
        }
        if (setgroups(1, &pw->pw_gid) != 0 || setgid(pw->pw_gid) != 0 ||
            setuid(pw->pw_uid) != 0 || setuid(0) == 0) {
                syslog(LOG_ERR, "becoming %s: %m", AUDIOD_USER);
                return 1;
        }
        rs_setup();
        state_load();
        syslog(LOG_INFO, "serving %s", path);

        for (;;) {
                struct pollfd pfd[3 + MAXCLIENTS];
                int map[MAXCLIENTS], np = 0, timeout = -1, active, recording;
                int64_t t = now_ms();

                active = ports_active();
                if (dfd >= 0 && !active) {
                        if (idlesince == 0)
                                idlesince = t;
                        if (t - idlesince >= IDLE_MS) {
                                dev_close(0);
                                idlesince = 0;
                        } else
                                timeout = (int)(idlesince + IDLE_MS - t);
                } else
                        idlesince = 0;
                if (dfd >= 0 && active && prefer[0] != '\0' &&
                    !is_prefer((unsigned int)dunit)) {
                        if (t >= watchat)
                                dev_watch();
                        if (dfd >= 0)
                                timeout = (int)(watchat > t ?
                                    watchat - t : RETRY_MS);
                }
                if (dfd < 0 && active) {
                        if (t >= retryat)
                                (void)dev_need();
                        if (dfd < 0)
                                timeout = (int)(retryat > t ?
                                    retryat - t : RETRY_MS);
                }
                recording = recs_active();
                if (cfd >= 0 && !recording) {
                        if (cidlesince == 0)
                                cidlesince = t;
                        if (t - cidlesince >= IDLE_MS) {
                                cap_close(0);
                                cidlesince = 0;
                        } else
                                timeout = soonest(timeout,
                                    (int)(cidlesince + IDLE_MS - t));
                } else
                        cidlesince = 0;
                if (cfd < 0 && recording) {
                        if (t >= cretryat)
                                (void)cap_need();
                        if (cfd < 0)
                                timeout = soonest(timeout, (int)(cretryat > t ?
                                    cretryat - t : RETRY_MS));
                }

                pfd[np].fd = lsock;
                pfd[np++].events = POLLIN;
                pfd[np].fd = dfd;               /* -1: not polled */
                pfd[np++].events = POLLOUT;
                pfd[np].fd = cfd;
                pfd[np++].events = POLLIN;
                for (int i = 0; i < MAXCLIENTS; i++) {
                        if (clients[i] == NULL)
                                continue;
                        map[np - 3] = i;
                        pfd[np].fd = clients[i]->fd;
                        pfd[np++].events = POLLIN;
                }
                if (poll(pfd, (nfds_t)np, timeout) < 0) {
                        if (errno == EINTR)
                                continue;
                        syslog(LOG_ERR, "poll: %m");
                        return 1;
                }
                if (dfd >= 0 && pfd[1].fd == dfd && pfd[1].revents != 0)
                        dev_period(pfd[1].revents);
                if (cfd >= 0 && pfd[2].fd == cfd && pfd[2].revents != 0)
                        cap_period(pfd[2].revents);
                if ((pfd[0].revents & POLLIN) != 0)
                        client_accept();
                for (int k = 3; k < np; k++) {
                        struct client *c = clients[map[k - 3]];

                        if (c != NULL && !c->dead && pfd[k].revents != 0)
                                client_input(c);
                }
                for (int i = 0; i < MAXCLIENTS; i++)
                        if (clients[i] != NULL && clients[i]->dead)
                                client_free(i);
        }
}
