/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

/*
 * USB Audio Class 1 PCM: an audio device (audio.h) for each stream,
 * playing or recording. Playing, the driver copies the ring into
 * isochronous packets, one a 1 ms frame, keeping UAC_DEPTH of them
 * queued; recording, it copies each packet that comes into the ring,
 * a mono microphone's samples to both channels. The level is the
 * control interface's: the first feature unit with a volume control on
 * the way from the stream's terminal to an output terminal (playing),
 * or back from it toward an input terminal (recording), its master
 * channel's, or else its first two channels' together.
 */

#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/systm.h>

#include <vm/page.h>

#include "dev/audio/audio.h"
#include "dev/usb/usbvar.h"

#define UAC_CLASS_AUDIO         1
#define UAC_CONTROL            1
#define UAC_STREAMING          2
#define UAC_CS_INTERFACE       0x24
#define UAC_CS_ENDPOINT        0x25
#define UAC_GENERAL            1
#define UAC_FORMAT_TYPE        2
#define UAC_TYPE_I             1
#define UAC_SET_CUR            1
#define UAC_GET_CUR            0x81
#define UAC_GET_MIN            0x82
#define UAC_GET_MAX            0x83
#define UAC_GET_RES            0x84
/* The control interface's descriptors (subtypes) and controls. */
#define UAC_AC_INPUT           2
#define UAC_AC_OUTPUT          3
#define UAC_AC_MIXER           4
#define UAC_AC_SELECTOR        5
#define UAC_AC_FEATURE         6
#define UAC_FU_MUTE            1       /* bmaControls bits, and selectors */
#define UAC_FU_VOLUME          2
#define UAC_VOL_SILENT         ((int16_t)0x8000)
#define UAC_SAMPLE_FREQ        0x0100
#define UAC_EP_FREQ_CONTROL    1

#define UAC_PACKET_FRAMES      (AUDIO_RATE / 1000)
#define UAC_PACKET_BYTES       (UAC_PACKET_FRAMES * 4)  /* 16-bit stereo */
#define UAC_DEPTH              8       /* packets queued: 8 ms */

struct uaudio_stream {
        uint8_t         as_link;        /* its terminal */
        uint8_t         as_alt;
        uint8_t         as_ep;          /* its address: UE_DIR_IN, records */
        uint8_t         as_channels;    /* 2, or 1 (recording only) */
        uint16_t        as_maxpacket;
        int             as_set_rate;
};

struct uaudio {
        struct audio_device ua_audio;
        struct usb_dev  *ua_dev;
        unsigned int    ua_interface;
        struct uaudio_stream ua_stream;
        /* The feature unit with the level, if ua_fu != 0. */
        uint8_t         ua_fu;
        uint8_t         ua_ac;          /* the control interface */
        uint8_t         ua_volch[2];    /* {0}, the master, or {1, 2} */
        uint8_t         ua_hasmute;
        int16_t         ua_volmin, ua_volmax, ua_volres;  /* 1/256 dB */
        struct usb_iso  *ua_iso;        /* while started */
        uint32_t        ua_rdoff;       /* the next packet's; au_spin */
        uint32_t        ua_left;        /* bytes to the period's end */
        int             ua_in;          /* it records */
};

static int uaudio_stop(struct audio_device *);

static uint32_t
uaudio_freq(const uint8_t *s)
{
        return (uint32_t)s[0] | (uint32_t)s[1] << 8 | (uint32_t)s[2] << 16;
}

/*
 * 0 for unsupported, 1 for fixed 48 kHz, or 2 if the rate must be set;
 * 16-bit, two channels or (if mono may be) one.
 */
static int
uaudio_format(const uint8_t *d, size_t len, int mono, uint8_t *channels)
{
        unsigned int n;

        if (len < 8 || d[3] != UAC_TYPE_I ||
            (d[4] != 2 && !(mono && d[4] == 1)) || d[5] != 2 || d[6] != 16)
                return 0;
        *channels = d[4];
        n = d[7];
        if (n == 0)
                return len >= 14 && uaudio_freq(d + 8) <= AUDIO_RATE &&
                    AUDIO_RATE <= uaudio_freq(d + 11) ? 2 : 0;
        if (len < 8 + 3 * n)
                return 0;
        for (unsigned int i = 0; i < n; i++)
                if (uaudio_freq(d + 8 + 3 * i) == AUDIO_RATE)
                        return n == 1 ? 1 : 2;
        return 0;
}

static int
uaudio_stream(const uint8_t *d, size_t len, struct uaudio_stream *stream)
{
        unsigned int endpoints = 0;
        int pcm = 0, format = 0, rate_control = 0;
        const uint8_t *fmt = NULL;
        size_t fmtlen = 0;

        if (d[UID_NENDPOINTS] != 1)
                return 0;
        stream->as_alt = d[UID_ALTSETTING];
        stream->as_ep = 0;
        stream->as_channels = 2;
        for (size_t off = d[0]; len - off >= 2;) {
                const uint8_t *sub = d + off;
                size_t size = sub[0];

                if (size < 2 || size > len - off)
                        return 0;
                if (sub[1] == UDESC_INTERFACE)
                        break;
                if (sub[1] == UAC_CS_INTERFACE && size >= 3) {
                        if (sub[2] == UAC_GENERAL) {
                                pcm = size >= 7 && sub[5] == 1 && sub[6] == 0;
                                stream->as_link = sub[3];
                        }
                        if (sub[2] == UAC_FORMAT_TYPE) {
                                fmt = sub;
                                fmtlen = size;
                        }
                } else if (sub[1] == UDESC_ENDPOINT) {
                        unsigned int attr, addr, sync;

                        if (size < 7 || ++endpoints != 1)
                                return 0;
                        attr = sub[UED_ATTRIBUTES] & 0x3f;
                        addr = sub[UED_ADDRESS];
                        sync = (attr >> 2) & 3;
                        /*
                         * Playing: adaptive or synchronous, with no
                         * feedback pipe; recording, asynchronous too.
                         */
                        if ((attr & 3) != UE_ISOCHRONOUS ||
                            (sync != 2 && sync != 3 &&
                            !((addr & UE_DIR_IN) != 0 && sync == 1)) ||
                            (addr & 0x0f) == 0 || (addr & 0x70) != 0 ||
                            sub[UED_INTERVAL] != 1 ||
                            (size >= 9 && sub[8] != 0))
                                return 0;
                        stream->as_ep = sub[UED_ADDRESS];
                        stream->as_maxpacket = sub[UED_MAXPACKET] |
                            (uint16_t)sub[UED_MAXPACKET + 1] << 8;
                } else if (sub[1] == UAC_CS_ENDPOINT && size >= 4 &&
                    sub[2] == UAC_GENERAL && endpoints == 1) {
                        rate_control = (sub[3] & UAC_EP_FREQ_CONTROL) != 0;
                }
                off += size;
        }
        if (fmt != NULL)
                format = uaudio_format(fmt, fmtlen,
                    (stream->as_ep & UE_DIR_IN) != 0, &stream->as_channels);
        stream->as_set_rate = format == 2;
        return pcm && format != 0 && (!stream->as_set_rate || rate_control) &&
            stream->as_ep != 0 && stream->as_maxpacket >=
            UAC_PACKET_FRAMES * 2u * stream->as_channels &&
            stream->as_maxpacket <= 1023;
}

/* The next packet from the ring; a period's end, as it passes. */
static void
uaudio_fill(void *arg, uint8_t *buf, size_t len)
{
        struct uaudio *sc = arg;
        struct audio_device *dev = &sc->ua_audio;
        int s, ended = 0;

        /* Periods are whole packets, so a packet never wraps the ring. */
        s = spin_lock(&dev->au_spin);
        memcpy(buf, dev->au_ringva + sc->ua_rdoff, len);
        sc->ua_rdoff = (uint32_t)((sc->ua_rdoff + len) % dev->au_ringbytes);
        if ((sc->ua_left -= (uint32_t)len) == 0) {
                sc->ua_left = dev->au_periodbytes;
                ended = 1;
        }
        spin_unlock(&dev->au_spin, s);
        if (ended)
                audio_period(dev);
}

/*
 * A packet that came, into the ring (stereo, a mono sample twice); a
 * period's end, as it passes. Packets come of whole frames.
 */
static void
uaudio_take(void *arg, uint8_t *buf, size_t len)
{
        struct uaudio *sc = arg;
        struct audio_device *dev = &sc->ua_audio;
        size_t bpf = 2u * sc->ua_stream.as_channels;
        unsigned int ended = 0;
        int s;

        s = spin_lock(&dev->au_spin);
        for (size_t i = 0; i + bpf <= len; i += bpf) {
                uint8_t *to = dev->au_ringva + sc->ua_rdoff;

                memcpy(to, buf + i, 2);
                memcpy(to + 2, buf + i + (bpf == 4 ? 2 : 0), 2);
                sc->ua_rdoff = (sc->ua_rdoff + 4) % dev->au_ringbytes;
                if ((sc->ua_left -= 4) == 0) {
                        sc->ua_left = dev->au_periodbytes;
                        ended++;
                }
        }
        spin_unlock(&dev->au_spin, s);
        while (ended-- > 0)
                audio_period(dev);
}

/* --- The level. --- */

static int
uaudio_volreq(struct uaudio *sc, uint8_t req, uint8_t sel, uint8_t ch,
    void *buf, uint16_t len)
{
        uint8_t type = (req & 0x80) != 0 ? UT_READ : UT_WRITE;

        return usb_control(sc->ua_dev, type | UT_CLASS | UT_INTERFACE, req,
            (uint16_t)(sel << 8 | ch), (uint16_t)(sc->ua_fu << 8 | sc->ua_ac),
            buf, len) == len ? 0 : EIO;
}

static int
uaudio_getvol(struct uaudio *sc, uint8_t req, uint8_t ch, int16_t *v)
{
        uint8_t b[2];

        if (uaudio_volreq(sc, req, UAC_FU_VOLUME, ch, b, 2) != 0)
                return EIO;
        *v = (int16_t)(b[0] | b[1] << 8);
        return 0;
}

/* Hundredths of a dB from 1/256 dB, rounded to the nearest, and back. */
static int32_t
uaudio_cdb(int32_t v)
{
        return (v * 100 + (v < 0 ? -128 : 128)) / 256;
}

static int16_t
uaudio_raw(const struct uaudio *sc, int32_t cdb)
{
        int32_t v = (cdb * 256 + (cdb < 0 ? -50 : 50)) / 100;

        return (int16_t)(v < sc->ua_volmin ? sc->ua_volmin :
            v > sc->ua_volmax ? sc->ua_volmax : v);
}

/* The level as au_vol says, on each channel that has it. */
static int
uaudio_putvol(struct uaudio *sc)
{
        const struct audio_device *dev = &sc->ua_audio;
        int16_t v = uaudio_raw(sc, dev->au_vol.av_level);
        uint8_t b[2] = { (uint8_t)v, (uint8_t)((uint16_t)v >> 8) };
        uint8_t m = dev->au_vol.av_mute != 0;

        for (unsigned int i = 0; i < 2; i++) {
                uint8_t ch = sc->ua_volch[i];

                if (i > 0 && ch == 0)
                        break;
                if (uaudio_volreq(sc, UAC_SET_CUR, UAC_FU_VOLUME, ch, b,
                    2) != 0 || (sc->ua_hasmute &&
                    uaudio_volreq(sc, UAC_SET_CUR, UAC_FU_MUTE, ch, &m,
                    1) != 0))
                        return EIO;
        }
        return 0;
}

/* The unit's control bits for channel ch, or 0. */
static uint32_t
uaudio_fu_controls(const uint8_t *fu, size_t size, unsigned int ch)
{
        unsigned int n = fu[5];
        uint32_t bits = 0;

        if (n == 0 || 6 + (size_t)n * (ch + 1) > size)
                return 0;
        for (unsigned int i = 0; i < n && i < 4; i++)
                bits |= (uint32_t)fu[6 + n * ch + i] << (8 * i);
        return bits;
}

/*
 * The control interface's descriptors after its interface descriptor
 * at cfg + off: the first feature unit with a volume control on the
 * way from terminal link to an output terminal.
 */
static void
uaudio_find_fu(struct uaudio *sc, const uint8_t *cfg, size_t len,
    size_t acoff)
{
        uint8_t from = sc->ua_stream.as_link;
        size_t start = acoff + cfg[acoff];

        for (unsigned int hop = 0; hop < 16; hop++) {
                const uint8_t *next = NULL;

                for (size_t off = start; len - off >= 3 && cfg[off] >= 3 &&
                    cfg[off] <= len - off; off += cfg[off]) {
                        const uint8_t *d = cfg + off;
                        size_t size = d[0];

                        if (d[1] == UDESC_INTERFACE)
                                break;
                        if (d[1] != UAC_CS_INTERFACE)
                                continue;
                        if ((d[2] == UAC_AC_FEATURE && size >= 7 &&
                            d[4] == from) ||
                            (d[2] == UAC_AC_OUTPUT && size >= 9 &&
                            d[7] == from)) {
                                next = d;
                                break;
                        }
                        if ((d[2] == UAC_AC_MIXER ||
                            d[2] == UAC_AC_SELECTOR) && size >= 5 &&
                            (size_t)5 + d[4] <= size) {
                                for (unsigned int i = 0; i < d[4]; i++)
                                        if (d[5 + i] == from)
                                                next = d;
                                if (next != NULL)
                                        break;
                        }
                }
                if (next == NULL || next[2] == UAC_AC_OUTPUT)
                        return;
                if (next[2] == UAC_AC_FEATURE) {
                        uint32_t master = uaudio_fu_controls(next, next[0], 0);
                        uint32_t left = uaudio_fu_controls(next, next[0], 1);
                        uint32_t right = uaudio_fu_controls(next, next[0], 2);

                        if ((master & UAC_FU_VOLUME) != 0) {
                                sc->ua_volch[0] = 0;
                                sc->ua_volch[1] = 0;
                                sc->ua_hasmute = (master & UAC_FU_MUTE) != 0;
                        } else if ((left & right & UAC_FU_VOLUME) != 0) {
                                sc->ua_volch[0] = 1;
                                sc->ua_volch[1] = 2;
                                sc->ua_hasmute =
                                    (left & right & UAC_FU_MUTE) != 0;
                        } else {
                                from = next[3];
                                continue;
                        }
                        sc->ua_fu = next[3];
                        sc->ua_ac = cfg[acoff + UID_NUMBER];
                        return;
                }
                from = next[3];
        }
}

/*
 * Recording: the first feature unit with a volume control on the way
 * back from the stream's terminal (an output terminal) toward an input
 * terminal, each unit by its source (a mixer's or selector's first).
 */
static void
uaudio_find_fu_in(struct uaudio *sc, const uint8_t *cfg, size_t len,
    size_t acoff)
{
        uint8_t id = sc->ua_stream.as_link;
        size_t start = acoff + cfg[acoff];

        for (unsigned int hop = 0; hop < 16 && id != 0; hop++) {
                const uint8_t *unit = NULL;

                for (size_t off = start; len - off >= 4 && cfg[off] >= 4 &&
                    cfg[off] <= len - off; off += cfg[off]) {
                        const uint8_t *d = cfg + off;

                        if (d[1] == UDESC_INTERFACE)
                                break;
                        if (d[1] == UAC_CS_INTERFACE && d[3] == id &&
                            d[2] >= UAC_AC_INPUT && d[2] <= UAC_AC_FEATURE) {
                                unit = d;
                                break;
                        }
                }
                if (unit == NULL || unit[2] == UAC_AC_INPUT)
                        return;
                if (unit[2] == UAC_AC_FEATURE && unit[0] >= 7) {
                        uint32_t master = uaudio_fu_controls(unit, unit[0], 0);
                        uint32_t left = uaudio_fu_controls(unit, unit[0], 1);
                        uint32_t right = uaudio_fu_controls(unit, unit[0], 2);

                        if ((master & UAC_FU_VOLUME) != 0) {
                                sc->ua_volch[0] = sc->ua_volch[1] = 0;
                                sc->ua_hasmute = (master & UAC_FU_MUTE) != 0;
                        } else if ((left & right & UAC_FU_VOLUME) != 0) {
                                sc->ua_volch[0] = 1;
                                sc->ua_volch[1] = 2;
                                sc->ua_hasmute =
                                    (left & right & UAC_FU_MUTE) != 0;
                        } else if ((left & UAC_FU_VOLUME) != 0 &&
                            sc->ua_stream.as_channels == 1) {
                                sc->ua_volch[0] = 1;
                                sc->ua_volch[1] = 0;
                                sc->ua_hasmute = (left & UAC_FU_MUTE) != 0;
                        } else {
                                id = unit[4];
                                continue;
                        }
                        sc->ua_fu = unit[3];
                        sc->ua_ac = cfg[acoff + UID_NUMBER];
                        return;
                }
                if (unit[2] == UAC_AC_OUTPUT && unit[0] >= 9)
                        id = unit[7];
                else if (unit[2] == UAC_AC_FEATURE)
                        id = unit[4];
                else if (unit[0] >= 6 && unit[4] >= 1)
                        id = unit[5];   /* a mixer's or selector's first */
                else
                        return;
        }
}

/* The level's range and where it is now, from the unit; else none. */
static void
uaudio_volume_setup(struct uaudio *sc)
{
        struct audio_device *dev = &sc->ua_audio;
        int16_t lo, hi, res, cur;
        int32_t step;
        uint8_t m = 0;

        if (sc->ua_fu == 0)
                return;
        if (uaudio_getvol(sc, UAC_GET_MIN, sc->ua_volch[0], &lo) != 0 ||
            uaudio_getvol(sc, UAC_GET_MAX, sc->ua_volch[0], &hi) != 0 ||
            uaudio_getvol(sc, UAC_GET_RES, sc->ua_volch[0], &res) != 0 ||
            uaudio_getvol(sc, UAC_GET_CUR, sc->ua_volch[0], &cur) != 0 ||
            lo == UAC_VOL_SILENT || hi <= lo || res <= 0 || res > hi - lo) {
                sc->ua_fu = 0;
                return;
        }
        if (sc->ua_hasmute && uaudio_volreq(sc, UAC_GET_CUR, UAC_FU_MUTE,
            sc->ua_volch[0], &m, 1) != 0)
                sc->ua_hasmute = 0;
        sc->ua_volmin = lo;
        sc->ua_volmax = hi;
        sc->ua_volres = res;
        /*
         * The core's steps run from au_volmin: the range is cut to whole
         * steps about 0 dB, so that 0 dB is one, whatever the unit's
         * own limits.
         */
        step = uaudio_cdb(res) > 0 ? uaudio_cdb(res) : 1;
        dev->au_flags = AUDIO_HASVOL | (sc->ua_hasmute ? AUDIO_HASMUTE : 0);
        dev->au_volmin = uaudio_cdb(lo) / step * step;
        dev->au_volmax = uaudio_cdb(hi) / step * step;
        dev->au_volstep = step;
        if (dev->au_volmin >= dev->au_volmax) {
                dev->au_flags = 0;
                sc->ua_fu = 0;
                return;
        }
        dev->au_vol.av_level = cur == UAC_VOL_SILENT ? dev->au_volmin :
            audio_snap(dev, uaudio_cdb(cur));
        dev->au_vol.av_mute = m != 0;
}

static int
uaudio_start(struct audio_device *dev)
{
        struct uaudio *sc = (struct uaudio *)dev;
        const struct uaudio_stream *stream = &sc->ua_stream;
        struct usb_dev *ud = sc->ua_dev;

        if (usb_enter(ud) != 0)
                return ENODEV;
        sc->ua_iso = usb_iso_open(ud, stream->as_ep, stream->as_maxpacket);
        if (sc->ua_iso == NULL) {
                usb_leave(ud);
                return EIO;
        }
        if (usb_control(ud, UT_WRITE | UT_INTERFACE, UR_SET_INTERFACE,
            stream->as_alt, sc->ua_interface, NULL, 0) != 0)
                goto fail;
        if (stream->as_set_rate) {
                uint8_t rate[3] = { AUDIO_RATE & 0xff,
                    (AUDIO_RATE >> 8) & 0xff, AUDIO_RATE >> 16 };

                if (usb_control(ud, UT_WRITE | UT_CLASS | UT_ENDPOINT,
                    UAC_SET_CUR, UAC_SAMPLE_FREQ, stream->as_ep, rate,
                    sizeof(rate)) != sizeof(rate))
                        goto fail;
        }
        if (sc->ua_fu != 0 && uaudio_putvol(sc) != 0)
                goto fail;
        sc->ua_rdoff = 0;
        sc->ua_left = dev->au_periodbytes;
        /* Recording, room for the most a packet may bring. */
        if (usb_iso_start(sc->ua_iso, sc->ua_in ? stream->as_maxpacket :
            UAC_PACKET_BYTES, UAC_DEPTH, sc->ua_in ? uaudio_take :
            uaudio_fill, sc) == 0) {
                usb_leave(ud);
                return 0;
        }
fail:
        (void)uaudio_stop(dev);
        usb_leave(ud);
        return EIO;
}

static int
uaudio_stop(struct audio_device *dev)
{
        struct uaudio *sc = (struct uaudio *)dev;
        struct usb_iso *iso = sc->ua_iso;
        uint32_t code;
        unsigned int errors;
        int error;

        if (iso == NULL)
                return 0;
        /* Unplugged, the controller frees the stream; held, it waits. */
        if (usb_enter(sc->ua_dev) != 0) {
                sc->ua_iso = NULL;
                return 0;
        }
        errors = usb_iso_errors(iso, &code);
        if (errors != 0)
                printf("%s: %u packets failed, the last %u\n",
                    usb_name(sc->ua_dev), errors, code);
        error = usb_iso_close(iso);
        if (error == 0 || error == USB_ERR_GONE || usb_gone(sc->ua_dev))
                sc->ua_iso = NULL;
        if (error == 0)
                error = usb_control(sc->ua_dev, UT_WRITE | UT_INTERFACE,
                    UR_SET_INTERFACE, 0, sc->ua_interface, NULL, 0) != 0 ?
                    EIO : 0;
        else
                error = sc->ua_iso == NULL ? 0 : EIO;
        if (error != 0 && usb_gone(sc->ua_dev))
                error = 0;
        usb_leave(sc->ua_dev);
        return error;
}

/*
 * Playing, the packets queued are taken but not yet heard; recording,
 * a packet comes whole, so nothing is held.
 */
static uint32_t
uaudio_pos(struct audio_device *dev, uint32_t *delay)
{
        struct uaudio *sc = (struct uaudio *)dev;

        *delay = sc->ua_in ? 0 : UAC_DEPTH * UAC_PACKET_FRAMES;
        return sc->ua_rdoff;
}

static int
uaudio_setvol(struct audio_device *dev)
{
        struct uaudio *sc = (struct uaudio *)dev;
        int error;

        if (sc->ua_fu == 0)
                return ENOTSUP;
        if (usb_enter(sc->ua_dev) != 0)
                return ENODEV;
        error = uaudio_putvol(sc);
        usb_leave(sc->ua_dev);
        return error;
}

static void
uaudio_release(struct audio_device *dev)
{
        kmem_free(dev, sizeof(struct uaudio));
}

static const struct audio_ops uaudio_ops = {
        uaudio_start, uaudio_stop, uaudio_pos, uaudio_setvol, uaudio_release
};

static void
uaudio_detach(void *arg)
{
        audio_unregister(&((struct uaudio *)arg)->ua_audio);
}

/* An audio device for the stream, until the device is unplugged. */
static void
uaudio_attach(struct usb_dev *ud, unsigned int interface,
    const struct uaudio_stream *stream, const uint8_t *cfg, size_t len,
    size_t acoff)
{
        struct uaudio *sc = kmem_zalloc(sizeof(*sc), KM_SLEEP);
        struct audio_device *dev = &sc->ua_audio;

        sc->ua_dev = ud;
        sc->ua_interface = interface;
        sc->ua_stream = *stream;
        sc->ua_in = (stream->as_ep & UE_DIR_IN) != 0;
        dev->au_name = sc->ua_in ? "uaudio-in" : "uaudio";
        dev->au_ops = &uaudio_ops;
        dev->au_formats[0].af_encoding = AUDIO_S16LE;
        dev->au_formats[0].af_rate = AUDIO_RATE;
        dev->au_formats[0].af_channels = 2;
        dev->au_nformats = 1;
        dev->au_align = UAC_PACKET_FRAMES;      /* whole packets */
        dev->au_minperiods = 2;
        dev->au_maxperiods = 32;
        if (acoff < len) {
                if (sc->ua_in)
                        uaudio_find_fu_in(sc, cfg, len, acoff);
                else
                        uaudio_find_fu(sc, cfg, len, acoff);
                uaudio_volume_setup(sc);
        }
        if (sc->ua_in)
                dev->au_flags |= AUDIO_CAPTURE;
        if (sc->ua_fu != 0)
                printf("%s: level %d to %d dB in steps of %d.%02d%s\n",
                    usb_name(ud), dev->au_volmin / 100, dev->au_volmax / 100,
                    dev->au_volstep / 100, dev->au_volstep % 100,
                    sc->ua_hasmute ? ", mute" : "");
        if (audio_ring_alloc(dev) != 0) {
                kmem_free(sc, sizeof(*sc));
                return;
        }
        if (audio_register(dev) != 0) {
                page_free(dev->au_ring, AUDIO_RING_ORDER);
                kmem_free(sc, sizeof(*sc));
                return;
        }
        if (usb_on_detach(ud, uaudio_detach, sc) != 0)
                printf("%s: no detach callback\n", usb_name(ud));
}

int
uaudio_probe(struct usb_dev *ud, const uint8_t *cfg, size_t cfglen,
    size_t at)
{
        const uint8_t *d = cfg + at;
        size_t len = cfglen - at, acoff = cfglen;
        unsigned int interface;

        if (len < 9 || d[0] < 9 || d[0] > len ||
            d[UID_CLASS] != UAC_CLASS_AUDIO || d[UID_SUBCLASS] != UAC_STREAMING ||
            d[UID_PROTOCOL] != 0 || d[UID_ALTSETTING] != 0 ||
            d[UID_NENDPOINTS] != 0 || !usb_fullspeed(ud))
                return -1;
        interface = d[UID_NUMBER];
        /* The control interface: the last before this one. */
        for (size_t off = 0; off < at && cfglen - off >= 2 && cfg[off] >= 2;
            off += cfg[off])
                if (cfg[off + 1] == UDESC_INTERFACE && cfg[off] >= 9 &&
                    cfg[off + UID_CLASS] == UAC_CLASS_AUDIO &&
                    cfg[off + UID_SUBCLASS] == UAC_CONTROL)
                        acoff = off;
        for (size_t off = d[0]; len - off >= 2;) {
                const uint8_t *alt = d + off;
                size_t size = alt[0];

                if (size < 2 || size > len - off)
                        return -1;
                if (alt[1] == UDESC_INTERFACE) {
                        struct uaudio_stream stream;

                        if (size < 9 || alt[UID_NUMBER] != interface)
                                break;
                        if (alt[UID_ALTSETTING] != 0 &&
                            alt[UID_CLASS] == UAC_CLASS_AUDIO &&
                            alt[UID_SUBCLASS] == UAC_STREAMING &&
                            alt[UID_PROTOCOL] == 0 &&
                            uaudio_stream(alt, len - off, &stream)) {
                                printf("%s: USB Audio 1, interface %u alt %u, "
                                    "48 kHz %s PCM %s\n", usb_name(ud),
                                    interface, stream.as_alt,
                                    stream.as_channels == 1 ? "mono" :
                                    "stereo", (stream.as_ep & UE_DIR_IN) !=
                                    0 ? "in" : "out");
                                uaudio_attach(ud, interface, &stream, cfg,
                                    cfglen, acoff);
                                return 0;
                        }
                }
                off += size;
        }
        return -1;
}
