/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

/* USB Audio Class 1 stereo PCM playback. */

#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/systm.h>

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
#define UAC_PACKET_BYTES       (UAC_PACKET_FRAMES * AUDIO_FRAME_BYTES)
#define UAC_TONE_PACKETS       224
#define UAC_TOTAL_PACKETS      250

struct uaudio_stream {
        uint8_t         as_alt;
        uint8_t         as_ep;
        uint16_t        as_maxpacket;
        int             as_set_rate;
};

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

static int
uaudio_tone(struct usb_dev *ud, unsigned int interface,
    const struct uaudio_stream *stream)
{
        const size_t bytes = UAC_TOTAL_PACKETS * UAC_PACKET_BYTES;
        struct usb_iso *iso;
        int16_t *pcm;
        int error = EIO;

        iso = usb_iso_open(ud, stream->as_ep, stream->as_maxpacket);
        if (iso == NULL)
                return EIO;
        if (usb_control(ud, UT_WRITE | UT_INTERFACE, UR_SET_INTERFACE,
            stream->as_alt, interface, NULL, 0) != 0) {
                (void)usb_iso_close(iso);
                return EIO;
        }
        if (stream->as_set_rate) {
                uint8_t rate[3] = { AUDIO_RATE & 0xff,
                    (AUDIO_RATE >> 8) & 0xff, AUDIO_RATE >> 16 };

                if (usb_control(ud, UT_WRITE | UT_CLASS | UT_ENDPOINT,
                    UAC_SET_CUR, UAC_SAMPLE_FREQ, stream->as_ep, rate,
                    sizeof(rate)) != sizeof(rate))
                        goto stop;
        }

        pcm = kmem_zalloc(bytes, KM_SLEEP);
        audio_fill_tone(pcm, UAC_TONE_PACKETS * UAC_PACKET_FRAMES);
        if (usb_iso_send(iso, pcm, UAC_PACKET_BYTES, UAC_TOTAL_PACKETS) == 0) {
                error = 0;
                delay(HZ / 20);         /* the device's playback FIFO drains */
        }
        kmem_free(pcm, bytes);
stop:
        if (usb_iso_close(iso) != 0)
                return EIO;
        if (usb_control(ud, UT_WRITE | UT_INTERFACE, UR_SET_INTERFACE, 0,
            interface, NULL, 0) != 0)
                return EIO;
        return error;
}

int
uaudio_probe(struct usb_dev *ud, const uint8_t *d, size_t len, int test)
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
                                if (test)
                                        audio_test_result("uaudio",
                                            uaudio_tone(ud, interface, &stream));
                                return 0;
                        }
                }
                off += size;
        }
        return -1;
}
