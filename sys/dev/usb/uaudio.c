/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

/*
 * USB Audio Class 1 stereo PCM playback: an audio device (audio.h)
 * whose ring the driver copies into isochronous packets, one a 1 ms
 * frame, keeping UAC_DEPTH of them queued. No output level yet: that
 * is the control interface's feature unit.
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
#define UAC_STREAMING          2
#define UAC_CS_INTERFACE       0x24
#define UAC_CS_ENDPOINT        0x25
#define UAC_GENERAL            1
#define UAC_FORMAT_TYPE        2
#define UAC_TYPE_I             1
#define UAC_SET_CUR            1
#define UAC_SAMPLE_FREQ        0x0100
#define UAC_EP_FREQ_CONTROL    1

#define UAC_PACKET_FRAMES      (AUDIO_RATE / 1000)
#define UAC_PACKET_BYTES       (UAC_PACKET_FRAMES * 4)  /* 16-bit stereo */
#define UAC_DEPTH              8       /* packets queued: 8 ms */

struct uaudio_stream {
        uint8_t         as_alt;
        uint8_t         as_ep;
        uint16_t        as_maxpacket;
        int             as_set_rate;
};

struct uaudio {
        struct audio_device ua_audio;
        struct usb_dev  *ua_dev;
        unsigned int    ua_interface;
        struct uaudio_stream ua_stream;
        struct usb_iso  *ua_iso;        /* while started */
        uint32_t        ua_rdoff;       /* the next packet's; au_spin */
        uint32_t        ua_left;        /* bytes to the period's end */
};

static int uaudio_stop(struct audio_device *);

static uint32_t
uaudio_freq(const uint8_t *s)
{
        return (uint32_t)s[0] | (uint32_t)s[1] << 8 | (uint32_t)s[2] << 16;
}

/* 0 for unsupported, 1 for fixed 48 kHz, or 2 if the rate must be set. */
static int
uaudio_format(const uint8_t *d, size_t len)
{
        unsigned int n;

        if (len < 8 || d[3] != UAC_TYPE_I || d[4] != 2 || d[5] != 2 ||
            d[6] != 16)
                return 0;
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

        if (d[UID_NENDPOINTS] != 1)
                return 0;
        stream->as_alt = d[UID_ALTSETTING];
        stream->as_ep = 0;
        for (size_t off = d[0]; len - off >= 2;) {
                const uint8_t *sub = d + off;
                size_t size = sub[0];

                if (size < 2 || size > len - off)
                        return 0;
                if (sub[1] == UDESC_INTERFACE)
                        break;
                if (sub[1] == UAC_CS_INTERFACE && size >= 3) {
                        if (sub[2] == UAC_GENERAL)
                                pcm = size >= 7 && sub[5] == 1 && sub[6] == 0;
                        if (sub[2] == UAC_FORMAT_TYPE)
                                format = uaudio_format(sub, size);
                } else if (sub[1] == UDESC_ENDPOINT) {
                        unsigned int attr;

                        if (size < 7 || ++endpoints != 1)
                                return 0;
                        attr = sub[UED_ATTRIBUTES] & 0x3f;
                        /* Adaptive or synchronous data with no feedback pipe. */
                        if ((attr != (UE_ISOCHRONOUS | (2u << 2)) &&
                            attr != (UE_ISOCHRONOUS | (3u << 2))) ||
                            sub[UED_ADDRESS] == 0 || sub[UED_ADDRESS] > 15 ||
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
        stream->as_set_rate = format == 2;
        return pcm && format != 0 && (!stream->as_set_rate || rate_control) &&
            stream->as_ep != 0 && stream->as_maxpacket >= UAC_PACKET_BYTES &&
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
        sc->ua_rdoff = 0;
        sc->ua_left = dev->au_periodbytes;
        if (usb_iso_start(sc->ua_iso, UAC_PACKET_BYTES, UAC_DEPTH,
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

/* The packets queued are taken but not yet heard. */
static uint32_t
uaudio_pos(struct audio_device *dev, uint32_t *delay)
{
        struct uaudio *sc = (struct uaudio *)dev;

        *delay = UAC_DEPTH * UAC_PACKET_FRAMES;
        return sc->ua_rdoff;
}

static int
uaudio_setvol(struct audio_device *dev __unused)
{
        return ENOTSUP;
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
    const struct uaudio_stream *stream)
{
        struct uaudio *sc = kmem_zalloc(sizeof(*sc), KM_SLEEP);
        struct audio_device *dev = &sc->ua_audio;

        sc->ua_dev = ud;
        sc->ua_interface = interface;
        sc->ua_stream = *stream;
        dev->au_name = "uaudio";
        dev->au_ops = &uaudio_ops;
        dev->au_formats[0].af_encoding = AUDIO_S16LE;
        dev->au_formats[0].af_rate = AUDIO_RATE;
        dev->au_formats[0].af_channels = 2;
        dev->au_nformats = 1;
        dev->au_align = UAC_PACKET_FRAMES;      /* whole packets */
        dev->au_minperiods = 2;
        dev->au_maxperiods = 32;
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
uaudio_probe(struct usb_dev *ud, const uint8_t *d, size_t len)
{
        unsigned int interface;

        if (len < 9 || d[0] < 9 || d[0] > len ||
            d[UID_CLASS] != UAC_CLASS_AUDIO || d[UID_SUBCLASS] != UAC_STREAMING ||
            d[UID_PROTOCOL] != 0 || d[UID_ALTSETTING] != 0 ||
            d[UID_NENDPOINTS] != 0 || !usb_fullspeed(ud))
                return -1;
        interface = d[UID_NUMBER];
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
                                    "48 kHz stereo PCM out\n", usb_name(ud),
                                    interface, stream.as_alt);
                                uaudio_attach(ud, interface, &stream);
                                return 0;
                        }
                }
                off += size;
        }
        return -1;
}
