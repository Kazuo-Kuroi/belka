/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

/*
 * High Definition Audio's analog outputs: every output pin (line outs,
 * speakers, headphones, on any codec) plays the audio device's ring
 * (audio.h), through a converter. Each codec has an output stream of
 * its own, for its converters; the streams read the one ring, through
 * one buffer descriptor list of a descriptor a period, and are started
 * together (SSYNC). The first's descriptors each raise an interrupt at
 * their end, and its link position in buffer (LPIB) is the position.
 *
 * Recording is a second audio device, hda-in: the first input stream
 * fills its ring from one converter (ADC) on the first codec that has
 * inputs, through the microphone or line in chosen when it starts (one
 * a jack senses plugged in, else the first).
 *
 * The level is set on each output's amplifier nearest its converter,
 * in decibels. Speakers go quiet while headphones are in a jack that
 * senses them: a thread looks at the jacks twice a second.
 */

#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/systm.h>

#include <machine/atomic.h>
#include <machine/param.h>

#include <vm/kva.h>
#include <vm/page.h>

#include "dev/audio/audio.h"

#define HDA_GCAP        0x00
#define HDA_GCTL        0x08
#define HDA_STATESTS    0x0e
#define HDA_INTCTL      0x20
#define HDA_INTSTS      0x24
#define HDA_INT_GIE     (1u << 31)
#define HDA_CORBCTL     0x4c
#define HDA_RIRBCTL     0x5c
#define HDA_ICOI        0x60
#define HDA_ICII        0x64
#define HDA_ICIS        0x68
#define HDA_SSYNC       0x38
#define HDA_DPLBASE     0x70
#define HDA_DPUBASE     0x74

#define HDA_IC_BUSY     0x01
#define HDA_IC_VALID    0x02
#define HDA_CTL_RESET   0x01
#define HDA_CTL_RUN     0x02
#define HDA_CTL_IOCE    0x04
#define HDA_CTL_DEIE    0x10

#define HDA_SD_CTL      0x00
#define HDA_SD_TAG      0x02
#define HDA_SD_STS      0x03
#define HDA_SD_LPIB     0x04
#define HDA_SD_CBL      0x08
#define HDA_SD_LVI      0x0c
#define HDA_SD_FIFOS    0x10
#define HDA_SD_FMT      0x12
#define HDA_SD_BDPL     0x18
#define HDA_SD_BDPU     0x1c
#define HDA_SD_BASE     0x80
#define HDA_SD_SIZE     0x20
#define HDA_STS_BCIS    0x04
#define HDA_STS_ERROR   0x18
#define HDA_FMT_S16LE   0x0011          /* 48 kHz, 16 bits, two channels */
#define HDA_FMT_S24LE   0x0031          /* 24 bits, in 32-bit containers */
#define HDA_FMT_S32LE   0x0041

#define HDA_GET_PARAM   0xf00
#define HDA_GET_CONNS   0xf02
#define HDA_GET_CONFIG  0xf1c
#define HDA_GET_SENSE   0xf09
#define HDA_SET_SENSE   0x709           /* sense now */
#define HDA_SET_SELECT  0x701
#define HDA_SET_POWER   0x705
#define HDA_SET_STREAM  0x706
#define HDA_SET_PIN     0x707
#define HDA_SET_EAPD    0x70c
#define HDA_SET_FORMAT  0x20000
#define HDA_SET_AMP     0x30000

#define HDA_PAR_VENDOR  0x00
#define HDA_PAR_NODES   0x04
#define HDA_PAR_FG      0x05
#define HDA_PAR_WIDGET  0x09
#define HDA_PAR_PCM     0x0a
#define HDA_PAR_FORMATS 0x0b
#define HDA_PAR_PIN     0x0c
#define HDA_PAR_INAMP   0x0d
#define HDA_PAR_NCONNS  0x0e
#define HDA_PAR_OUTAMP  0x12

#define HDA_W_STEREO    (1u << 0)
#define HDA_W_INAMP     (1u << 1)
#define HDA_W_OUTAMP    (1u << 2)
#define HDA_W_AMPOV     (1u << 3)
#define HDA_W_FMTOV     (1u << 4)
#define HDA_W_CONNS     (1u << 8)
#define HDA_W_DIGITAL   (1u << 9)
#define HDA_W_POWER     (1u << 10)
#define HDA_W_TYPE(c)   (((c) >> 20) & 0x0f)

#define HDA_W_DAC       0
#define HDA_W_ADC       1
#define HDA_W_MIXER     2
#define HDA_W_SELECTOR  3
#define HDA_W_PIN       4
#define HDA_PIN_TRIGGER (1u << 1)       /* sensing must be asked for */
#define HDA_PIN_SENSE   (1u << 2)       /* presence is sensed */
#define HDA_PIN_OUT     (1u << 4)
#define HDA_PIN_IN      (1u << 5)
#define HDA_PIN_VREF50  (1u << 9)
#define HDA_PIN_VREF80  (1u << 12)
#define HDA_PIN_HP      (1u << 3)
#define HDA_PIN_EAPD    (1u << 16)
#define HDA_PCM_48K     (1u << 6)
#define HDA_PCM_16      (1u << 17)
#define HDA_PCM_24      (1u << 19)
#define HDA_PCM_32      (1u << 20)

/* A pin's default configuration: its connection, device and order. */
#define HDA_CFG_PORT(c)  ((c) >> 30)    /* 0 jack, 1 none, 2 fixed */
#define HDA_CFG_DEV(c)   (((c) >> 20) & 0x0f)
#define HDA_CFG_ASSOC(c) (((c) >> 4) & 0x0f)
#define HDA_CFG_SEQ(c)   ((c) & 0x0f)
#define HDA_PORT_NONE   1
#define HDA_PORT_FIXED  2

#define HDA_NODES       128
#define HDA_ROUTE_MAX   8
#define HDA_OUTS        8
#define HDA_INS         4
#define HDA_DEV_LINEIN  0x8             /* pin devices */
#define HDA_DEV_MIC     0xa
#define HDA_REG8(s, r)  (*(volatile uint8_t *)((s)->h_regs + (r)))
#define HDA_REG16(s, r) (*(volatile uint16_t *)((s)->h_regs + (r)))
#define HDA_REG32(s, r) (*(volatile uint32_t *)((s)->h_regs + (r)))

struct hda_route {
        uint8_t hr_nodes[HDA_ROUTE_MAX];  /* pin to converter */
        uint8_t hr_select[HDA_ROUTE_MAX];
        unsigned int hr_len;
};

/* The pins' devices, in the order they are looked for. */
enum { HDA_LINE, HDA_SPEAKER, HDA_HP };

struct hda_out {
        unsigned int    ho_codec, ho_fg;
        unsigned int    ho_stream;      /* its codec's, from 0 */
        struct hda_route ho_route;
        unsigned int    ho_kind;
        uint32_t        ho_pincap;
        uint32_t        ho_pcm;         /* its converter's sizes and rates */
        int             ho_jack;        /* headphones whose jack senses */
        int             ho_present;     /* plugged in, last sensed */
        int             ho_quiet;       /* a speaker, auto-muted */
        unsigned int    ho_volnode;     /* its amplifier, or 0 */
        int32_t         ho_volmin;      /* hundredths of a dB */
        int32_t         ho_volstep;
        unsigned int    ho_steps;
        int             ho_ampmute;     /* the amplifier mutes */
};

/* An input: a pin, its route from the converter, and its amplifier. */
struct hda_input {
        struct hda_route hn_route;      /* converter to pin */
        unsigned int    hn_mic;
        uint32_t        hn_pincap;
        int             hn_jack;        /* its jack senses */
        unsigned int    hn_volnode;     /* its amplifier, or 0 */
        int             hn_volin;       /* an input amplifier, */
        unsigned int    hn_volidx;      /* and which input */
        int32_t         hn_volmin;
        int32_t         hn_volstep;
        unsigned int    hn_steps;
        int             hn_ampmute;
};

struct hda;

/* The recording device. */
struct hda_in {
        struct audio_device hi_audio;
        struct hda      *hi_sc;
        unsigned int    hi_codec, hi_fg;
        struct hda_input hi_in[HDA_INS];
        unsigned int    hi_nin;
        unsigned int    hi_cur;         /* the input started */
        uint32_t        hi_pcm;
        unsigned int    hi_sd;          /* the first input stream's */
        uint8_t         hi_tag;
        struct page     *hi_bdl;
        uint32_t        *hi_bdlva;
        paddr_t         hi_bdlpa;
};

struct hda {
        struct audio_device h_audio;
        struct pci_dev *h_pci;
        volatile uint8_t *h_regs;
        unsigned int h_sd;              /* the first output stream's */
        unsigned int h_sdidx;           /* and its index, for interrupts */
        unsigned int h_nsd;             /* the streams, one a codec */
        struct hda_out h_out[HDA_OUTS]; /* the first leads: the level's */
        unsigned int h_nout;
        uint16_t h_fmt32;               /* AUDIO_S32LE's format, or 0 */
        struct mutex h_verb;            /* the immediate command registers */
        struct mutex h_lock;            /* the outputs' pins and levels */
        int h_routed;                   /* the routes enabled once */
        struct hda_in *h_in;            /* recording, or NULL */
        uint32_t h_running;             /* the streams' interrupt bits */
        struct page *h_bdl;             /* the buffer descriptor list */
        uint32_t *h_bdlva;
        paddr_t h_bdlpa;
};

struct hda_widgets {
        unsigned int hw_codec;
        unsigned int hw_fg;
        uint32_t hw_caps[HDA_NODES];
};

static int
hda_verb(struct hda *sc, unsigned int codec, unsigned int node,
    uint32_t cmd, uint32_t *response)
{
        int error = ETIMEDOUT;

        mutex_lock(&sc->h_verb);
        if ((HDA_REG16(sc, HDA_ICIS) & HDA_IC_BUSY) != 0)
                goto out;
        HDA_REG16(sc, HDA_ICIS) = HDA_IC_VALID;
        HDA_REG32(sc, HDA_ICOI) = (codec << 28) | (node << 20) | cmd;
        HDA_REG16(sc, HDA_ICIS) = HDA_IC_BUSY;
        for (int i = 0; i < 1000; i++) {
                if ((HDA_REG16(sc, HDA_ICIS) & (HDA_IC_BUSY | HDA_IC_VALID)) ==
                    HDA_IC_VALID) {
                        if (response != NULL)
                                *response = HDA_REG32(sc, HDA_ICII);
                        error = 0;
                        break;
                }
                drv_usecwait(10);
        }
out:
        mutex_unlock(&sc->h_verb);
        return error;
}

static uint32_t
hda_get(struct hda *sc, unsigned int codec, unsigned int node, uint32_t cmd)
{
        uint32_t response;

        return hda_verb(sc, codec, node, cmd, &response) == 0 ?
            response : UINT32_MAX;
}

static uint32_t
hda_param(struct hda *sc, unsigned int codec, unsigned int node,
    unsigned int param)
{
        return hda_get(sc, codec, node, (HDA_GET_PARAM << 8) | param);
}

/* Expand HDA short or long connection entries, including range entries. */
static unsigned int
hda_connections(struct hda *sc, const struct hda_widgets *w, unsigned int node,
    uint8_t conns[HDA_NODES])
{
        uint32_t cap = hda_param(sc, w->hw_codec, node, HDA_PAR_NCONNS);
        unsigned int width = (cap & 0x80) != 0 ? 16 : 8;
        unsigned int count = cap & 0x7f, packed = 32 / width;
        unsigned int range = 1u << (width - 1), used = 0, prev = 0;

        if (cap == UINT32_MAX)
                return 0;
        for (unsigned int i = 0; i < count;) {
                uint32_t entries = hda_get(sc, w->hw_codec, node,
                    (HDA_GET_CONNS << 8) | i);

                if (entries == UINT32_MAX)
                        return 0;
                for (unsigned int j = 0; j < packed && i < count; j++, i++) {
                        unsigned int entry = entries & (range * 2 - 1);
                        unsigned int last = entry & (range - 1);
                        unsigned int first = (entry & range) != 0 ?
                            prev + 1 : last;

                        if (last >= HDA_NODES || first > last ||
                            ((entry & range) != 0 && i == 0) ||
                            last - first + 1 > HDA_NODES - used)
                                return 0;
                        for (unsigned int n = first; n <= last; n++)
                                conns[used++] = (uint8_t)n;
                        prev = last;
                        entries >>= width;
                }
        }
        return used;
}

/* A stereo PCM converter at 48 kHz, 16 bits: its sizes; else 0. */
static uint32_t
hda_pcm_dac(struct hda *sc, const struct hda_widgets *w, unsigned int node)
{
        unsigned int src = (w->hw_caps[node] & HDA_W_FMTOV) != 0 ?
            node : w->hw_fg;
        uint32_t pcm = hda_param(sc, w->hw_codec, src, HDA_PAR_PCM);
        uint32_t fmt = hda_param(sc, w->hw_codec, src, HDA_PAR_FORMATS);
        const uint32_t need = HDA_PCM_48K | HDA_PCM_16;

        return (w->hw_caps[node] & HDA_W_STEREO) != 0 &&
            pcm != UINT32_MAX && fmt != UINT32_MAX &&
            (pcm & need) == need && (fmt & 1) != 0 ? pcm : 0;
}

/* Converter node, on codec, is one an output already has. */
static int
hda_dac_used(const struct hda *sc, unsigned int codec, unsigned int node)
{
        for (unsigned int i = 0; i < sc->h_nout; i++) {
                const struct hda_route *r = &sc->h_out[i].ho_route;

                if (sc->h_out[i].ho_codec == codec &&
                    r->hr_nodes[r->hr_len - 1] == node)
                        return 1;
        }
        return 0;
}

/*
 * Breadth first, so a long or cyclic path cannot hide a nearby DAC: one
 * that another output has (shared), or else one that none has.
 */
static int
hda_path(struct hda *sc, const struct hda_widgets *w, struct hda_route *route,
    unsigned int pin, int shared)
{
        uint8_t queue[HDA_NODES], parent[HDA_NODES], input[HDA_NODES];
        uint8_t depth[HDA_NODES];
        unsigned int tail = 1;

        memset(parent, UINT8_MAX, sizeof(parent));
        parent[pin] = queue[0] = (uint8_t)pin;
        depth[pin] = 0;
        for (unsigned int head = 0; head < tail; head++) {
                unsigned int node = queue[head];
                uint32_t cap = w->hw_caps[node];
                unsigned int type = HDA_W_TYPE(cap), count;
                uint8_t conns[HDA_NODES];

                if (cap == UINT32_MAX || (cap & HDA_W_DIGITAL) != 0)
                        continue;
                if (type == HDA_W_DAC && hda_pcm_dac(sc, w, node) != 0 &&
                    hda_dac_used(sc, w->hw_codec, node) == shared) {
                        route->hr_len = depth[node] + 1;
                        for (unsigned int i = route->hr_len - 1; i > 0; i--) {
                                route->hr_nodes[i] = (uint8_t)node;
                                route->hr_select[i - 1] = input[node];
                                node = parent[node];
                        }
                        route->hr_nodes[0] = (uint8_t)pin;
                        return 1;
                }
                if (depth[node] + 1 == HDA_ROUTE_MAX ||
                    (cap & HDA_W_CONNS) == 0 ||
                    (type != HDA_W_MIXER && type != HDA_W_SELECTOR &&
                    node != pin))
                        continue;
                count = hda_connections(sc, w, node, conns);
                if ((cap & HDA_W_INAMP) != 0 && count > 16)
                        count = 16;
                for (unsigned int i = 0; i < count; i++) {
                        unsigned int next = conns[i];

                        if (parent[next] != UINT8_MAX)
                                continue;
                        parent[next] = (uint8_t)node;
                        input[next] = (uint8_t)i;
                        depth[next] = depth[node] + 1;
                        queue[tail++] = (uint8_t)next;
                }
        }
        return 0;
}

/*
 * A new route goes through no selector another route on the codec sets
 * to another input.
 */
static int
hda_conflict(struct hda *sc, unsigned int codec, const struct hda_route *r)
{
        for (unsigned int i = 0; i < sc->h_nout; i++) {
                const struct hda_route *o = &sc->h_out[i].ho_route;

                if (sc->h_out[i].ho_codec != codec)
                        continue;
                for (unsigned int a = 1; a + 1 < r->hr_len; a++)
                        for (unsigned int b = 1; b + 1 < o->hr_len; b++)
                                if (r->hr_nodes[a] == o->hr_nodes[b] &&
                                    r->hr_select[a] != o->hr_select[b] &&
                                    HDA_W_TYPE(hda_param(sc, codec,
                                    r->hr_nodes[a], HDA_PAR_WIDGET)) ==
                                    HDA_W_SELECTOR)
                                        return 1;
        }
        return 0;
}

/* The output's amplifier: the one nearest its converter with steps. */
static void
hda_out_amp(struct hda *sc, struct hda_out *o)
{
        const struct hda_route *r = &o->ho_route;

        for (unsigned int i = r->hr_len; i-- > 0;) {
                unsigned int node = r->hr_nodes[i];
                uint32_t cap = hda_param(sc, o->ho_codec, node,
                    HDA_PAR_WIDGET);
                uint32_t amp;
                int32_t steps, offset, size;

                if (cap == UINT32_MAX || (cap & HDA_W_OUTAMP) == 0)
                        continue;
                amp = hda_param(sc, o->ho_codec,
                    (cap & HDA_W_AMPOV) != 0 ? node : o->ho_fg,
                    HDA_PAR_OUTAMP);
                if (amp == UINT32_MAX)
                        continue;
                offset = (int32_t)(amp & 0x7f);
                steps = (int32_t)((amp >> 8) & 0x7f);
                size = (int32_t)(((amp >> 16) & 0x7f) + 1) * 25;
                if (steps == 0 || offset > steps)
                        continue;
                o->ho_volnode = node;
                o->ho_volmin = -offset * size;
                o->ho_volstep = size;
                o->ho_steps = (unsigned int)steps;
                o->ho_ampmute = (amp & (1u << 31)) != 0;
                return;
        }
}

/*
 * The codec's output pins, line outs first, then speakers, then
 * headphones: each that is connected, with a route to a converter. A
 * line out other than the first of its association (a surround pair's)
 * is left out: the stream is stereo.
 */
static void
hda_find_outputs(struct hda *sc, unsigned int codec)
{
        uint32_t groups = hda_param(sc, codec, 0, HDA_PAR_NODES);
        unsigned int start = (groups >> 16) & 0xff, count = groups & 0xff;

        for (unsigned int fg = start; fg < start + count && fg < HDA_NODES;
            fg++) {
                struct hda_widgets w = { .hw_codec = codec, .hw_fg = fg };
                uint32_t range, config[HDA_NODES], fronts = 0;
                unsigned int first, last;

                if ((hda_param(sc, codec, fg, HDA_PAR_FG) & 0xff) != 1)
                        continue;
                range = hda_param(sc, codec, fg, HDA_PAR_NODES);
                first = (range >> 16) & 0xff;
                last = first + (range & 0xff);
                if (first == 0 || last > HDA_NODES)
                        continue;
                memset(w.hw_caps, 0xff, sizeof(w.hw_caps));
                for (unsigned int n = first; n < last; n++) {
                        w.hw_caps[n] = hda_param(sc, codec, n, HDA_PAR_WIDGET);
                        config[n] = HDA_W_TYPE(w.hw_caps[n]) == HDA_W_PIN ?
                            hda_get(sc, codec, n, HDA_GET_CONFIG << 8) :
                            UINT32_MAX;
                        if (config[n] != UINT32_MAX &&
                            HDA_CFG_DEV(config[n]) == HDA_LINE &&
                            HDA_CFG_SEQ(config[n]) == 0)
                                fronts |= 1u << HDA_CFG_ASSOC(config[n]);
                }
                for (unsigned int kind = HDA_LINE; kind <= HDA_HP; kind++) {
                        for (unsigned int n = first; n < last; n++) {
                                struct hda_out *o = &sc->h_out[sc->h_nout];
                                uint32_t c = config[n], pin;

                                if (sc->h_nout == HDA_OUTS)
                                        return;
                                if (c == UINT32_MAX ||
                                    HDA_CFG_PORT(c) == HDA_PORT_NONE ||
                                    HDA_CFG_DEV(c) != kind ||
                                    (w.hw_caps[n] & HDA_W_DIGITAL) != 0)
                                        continue;
                                if (kind == HDA_LINE && HDA_CFG_SEQ(c) != 0 &&
                                    (fronts & 1u << HDA_CFG_ASSOC(c)) != 0)
                                        continue;
                                pin = hda_param(sc, codec, n, HDA_PAR_PIN);
                                if (pin == UINT32_MAX ||
                                    (pin & HDA_PIN_OUT) == 0)
                                        continue;
                                memset(o, 0, sizeof(*o));
                                if (!hda_path(sc, &w, &o->ho_route, n, 1) &&
                                    !hda_path(sc, &w, &o->ho_route, n, 0))
                                        continue;
                                if (hda_conflict(sc, codec, &o->ho_route)) {
                                        printf("hda: codec %u pin %u: its "
                                            "route is another's\n", codec, n);
                                        continue;
                                }
                                o->ho_codec = codec;
                                o->ho_fg = fg;
                                o->ho_kind = kind;
                                o->ho_pincap = pin;
                                o->ho_jack = kind == HDA_HP &&
                                    (pin & HDA_PIN_SENSE) != 0 &&
                                    HDA_CFG_PORT(c) != HDA_PORT_FIXED;
                                o->ho_pcm = hda_pcm_dac(sc, &w,
                                    o->ho_route.hr_nodes[
                                    o->ho_route.hr_len - 1]);
                                hda_out_amp(sc, o);
                                sc->h_nout++;
                        }
                }
        }
}

static int
hda_set(struct hda *sc, unsigned int codec, unsigned int node,
    unsigned int verb, unsigned int data)
{
        return hda_verb(sc, codec, node, (verb << 8) | data, NULL);
}

/* An amplifier (an input's, by index, or the output) at its 0 dB step. */
static int
hda_amp(struct hda *sc, unsigned int codec, unsigned int fg,
    unsigned int node, unsigned int index, int out, uint32_t cap)
{
        unsigned int source = (cap & HDA_W_AMPOV) != 0 ? node : fg;
        uint32_t amp = hda_param(sc, codec, source,
            out ? HDA_PAR_OUTAMP : HDA_PAR_INAMP);
        unsigned int value = (out ? 0xb000 : 0x7000 | (index << 8)) |
            (amp & 0x7f);

        if (amp == UINT32_MAX)
                return EIO;
        return hda_verb(sc, codec, node, HDA_SET_AMP | value, NULL);
}

/*
 * The output's pin, on or off: off while it is auto-muted, or while the
 * device is muted and its amplifier cannot be. h_lock.
 */
static int
hda_pin(struct hda *sc, const struct hda_out *o)
{
        const struct audio_device *dev = &sc->h_audio;
        unsigned int pin = o->ho_route.hr_nodes[0], ctl = 0;

        if (!o->ho_quiet && !(dev->au_vol.av_mute && !o->ho_ampmute))
                ctl = (o->ho_pincap & HDA_PIN_HP) != 0 ? 0xc0 : 0x40;
        return hda_set(sc, o->ho_codec, pin, HDA_SET_PIN, ctl);
}

/* The output's level as au_vol says, its nearest step. h_lock. */
static int
hda_out_level(struct hda *sc, const struct hda_out *o)
{
        const struct audio_device *dev = &sc->h_audio;
        int32_t step;

        if (o->ho_volnode == 0)
                return 0;
        step = (dev->au_vol.av_level - o->ho_volmin + o->ho_volstep / 2) /
            o->ho_volstep;
        if (step < 0 || dev->au_vol.av_level < o->ho_volmin)
                step = 0;
        if (step > (int32_t)o->ho_steps)
                step = (int32_t)o->ho_steps;
        return hda_verb(sc, o->ho_codec, o->ho_volnode, HDA_SET_AMP | 0xb000 |
            (dev->au_vol.av_mute && o->ho_ampmute ? 0x80u : 0) |
            (unsigned int)step, NULL);
}

/* Headphones in a jack that senses them: plugged in now? */
static int
hda_sense(struct hda *sc, const struct hda_out *o)
{
        unsigned int pin = o->ho_route.hr_nodes[0];
        uint32_t sense;

        if ((o->ho_pincap & HDA_PIN_TRIGGER) != 0) {
                (void)hda_set(sc, o->ho_codec, pin, HDA_SET_SENSE, 0);
                drv_usecwait(100);
        }
        sense = hda_get(sc, o->ho_codec, pin, HDA_GET_SENSE << 8);
        return sense != UINT32_MAX && (sense & (1u << 31)) != 0;
}

/*
 * The jacks: speakers quiet while any headphones are in. h_lock; the
 * pins changed only once the routes are (hda_start).
 */
static void
hda_automute(struct hda *sc)
{
        int in = 0, was = -1;

        for (unsigned int i = 0; i < sc->h_nout; i++) {
                struct hda_out *o = &sc->h_out[i];

                if (o->ho_jack)
                        in |= o->ho_present = hda_sense(sc, o);
        }
        for (unsigned int i = 0; i < sc->h_nout; i++) {
                struct hda_out *o = &sc->h_out[i];

                if (o->ho_kind != HDA_SPEAKER || o->ho_quiet == in)
                        continue;
                was = o->ho_quiet;
                o->ho_quiet = in;
                if (sc->h_routed)
                        (void)hda_pin(sc, o);
        }
        if (was >= 0)
                printf("hda: headphones %s, speakers %s\n",
                    in ? "in" : "out", in ? "off" : "on");
}

static void
hda_jacks(void *arg)
{
        struct hda *sc = arg;

        for (;;) {
                delay(HZ / 2);
                mutex_lock(&sc->h_lock);
                hda_automute(sc);
                mutex_unlock(&sc->h_lock);
        }
}

/* The output's route powered, connected and unmuted, at format fmt. */
static int
hda_out_enable(struct hda *sc, const struct hda_out *o, uint16_t fmt)
{
        const struct hda_route *r = &o->ho_route;
        unsigned int pin = r->hr_nodes[0], dac = r->hr_nodes[r->hr_len - 1];
        int error = hda_set(sc, o->ho_codec, o->ho_fg, HDA_SET_POWER, 0);

        if (error != 0)
                return EIO;
        delay(1);               /* for the function group to power up */
        for (unsigned int i = 0; i < r->hr_len; i++) {
                unsigned int node = r->hr_nodes[i], sel = r->hr_select[i];
                uint32_t cap = hda_param(sc, o->ho_codec, node,
                    HDA_PAR_WIDGET);

                if (cap == UINT32_MAX)
                        return EIO;
                if ((cap & HDA_W_POWER) != 0 &&
                    hda_set(sc, o->ho_codec, node, HDA_SET_POWER, 0) != 0)
                        return EIO;
                if ((cap & HDA_W_CONNS) != 0 &&
                    HDA_W_TYPE(cap) != HDA_W_MIXER &&
                    hda_set(sc, o->ho_codec, node, HDA_SET_SELECT, sel) != 0)
                        return EIO;
                if ((cap & HDA_W_INAMP) != 0 &&
                    hda_amp(sc, o->ho_codec, o->ho_fg, node, sel, 0, cap) != 0)
                        return EIO;
                if ((cap & HDA_W_OUTAMP) != 0 &&
                    hda_amp(sc, o->ho_codec, o->ho_fg, node, 0, 1, cap) != 0)
                        return EIO;
        }
        if (hda_pin(sc, o) != 0 ||
            ((o->ho_pincap & HDA_PIN_EAPD) != 0 &&
            hda_set(sc, o->ho_codec, pin, HDA_SET_EAPD, 2) != 0) ||
            hda_verb(sc, o->ho_codec, dac, HDA_SET_FORMAT | fmt, NULL) != 0)
                return EIO;
        return hda_set(sc, o->ho_codec, dac, HDA_SET_STREAM,
            (o->ho_stream + 1) << 4);
}

static int
hda_wait8(struct hda *sc, unsigned int reg, uint8_t mask, uint8_t target)
{
        for (int i = 0; i < 1000; i++) {
                if ((HDA_REG8(sc, reg) & mask) == target)
                        return 0;
                drv_usecwait(10);
        }
        return ETIMEDOUT;
}

/* Output stream i's registers; its tag is i + 1. */
static unsigned int
hda_sdreg(const struct hda *sc, unsigned int i)
{
        return sc->h_sd + i * HDA_SD_SIZE;
}

static int
hda_sd_reset(struct hda *sc, unsigned int sd)
{
        unsigned int ctl = sd + HDA_SD_CTL;

        HDA_REG8(sc, ctl) = 0;
        if (hda_wait8(sc, ctl, HDA_CTL_RUN, 0) != 0)
                return ETIMEDOUT;
        HDA_REG8(sc, ctl) = HDA_CTL_RESET;
        if (hda_wait8(sc, ctl, HDA_CTL_RESET, HDA_CTL_RESET) != 0)
                return ETIMEDOUT;
        HDA_REG8(sc, ctl) = 0;
        return hda_wait8(sc, ctl, HDA_CTL_RESET, 0);
}

/* A stream's interrupt on or off, and bus mastering while any runs. */
static void
hda_run(struct hda *sc, uint32_t bit, int on)
{
        mutex_lock(&sc->h_lock);
        if (on)
                sc->h_running |= bit;
        else
                sc->h_running &= ~bit;
        HDA_REG32(sc, HDA_INTCTL) = sc->h_running != 0 ?
            HDA_INT_GIE | sc->h_running : 0;
        audio_busmaster(sc->h_pci, sc->h_running != 0);
        mutex_unlock(&sc->h_lock);
}

static int
hda_setvol(struct audio_device *dev)
{
        struct hda *sc = (struct hda *)dev;
        int error = 0;

        if ((dev->au_flags & AUDIO_HASVOL) == 0)
                return ENOTSUP;
        mutex_lock(&sc->h_lock);
        for (unsigned int i = 0; i < sc->h_nout; i++) {
                const struct hda_out *o = &sc->h_out[i];

                if (hda_out_level(sc, o) != 0 ||
                    (sc->h_routed && !o->ho_ampmute && hda_pin(sc, o) != 0))
                        error = EIO;
        }
        mutex_unlock(&sc->h_lock);
        return error;
}

static int
hda_start(struct audio_device *dev)
{
        struct hda *sc = (struct hda *)dev;
        uint32_t *bd = (uint32_t *)(void *)sc->h_bdlva;
        uint16_t fmt = dev->au_params.ap_format.af_encoding == AUDIO_S32LE ?
            sc->h_fmt32 : HDA_FMT_S16LE;
        uint32_t streams = 0;
        int error = 0;

        for (unsigned int i = 0; i < sc->h_nsd && error == 0; i++)
                error = hda_sd_reset(sc, hda_sdreg(sc, i));
        if (error != 0)
                return error;
        memset(bd, 0, PAGESIZE);
        for (unsigned int i = 0; i < dev->au_params.ap_periods; i++) {
                bd[4 * i] = (uint32_t)(dev->au_ringpa +
                    (paddr_t)i * dev->au_periodbytes);
                bd[4 * i + 2] = dev->au_periodbytes;
                bd[4 * i + 3] = 1;      /* an interrupt at its end */
        }
        membar_producer();
        for (unsigned int i = 0; i < sc->h_nsd; i++) {
                unsigned int sd = hda_sdreg(sc, i);

                HDA_REG32(sc, sd + HDA_SD_BDPL) = (uint32_t)sc->h_bdlpa;
                HDA_REG32(sc, sd + HDA_SD_BDPU) = 0;
                HDA_REG32(sc, sd + HDA_SD_CBL) = dev->au_ringbytes;
                HDA_REG16(sc, sd + HDA_SD_LVI) =
                    (uint16_t)(dev->au_params.ap_periods - 1);
                HDA_REG16(sc, sd + HDA_SD_FMT) = fmt;
                HDA_REG8(sc, sd + HDA_SD_TAG) = (uint8_t)((i + 1) << 4);
                HDA_REG8(sc, sd + HDA_SD_STS) = HDA_STS_BCIS | HDA_STS_ERROR;
                streams |= 1u << (sc->h_sdidx + i);
        }
        mutex_lock(&sc->h_lock);
        hda_automute(sc);
        for (unsigned int i = 0; i < sc->h_nout && error == 0; i++)
                if (hda_out_enable(sc, &sc->h_out[i], fmt) != 0 ||
                    hda_out_level(sc, &sc->h_out[i]) != 0)
                        error = EIO;
        sc->h_routed = 1;
        mutex_unlock(&sc->h_lock);
        if (error != 0)
                return error;
        hda_run(sc, 1u << sc->h_sdidx, 1);
        /* Held by SSYNC until every stream runs, then let go together. */
        HDA_REG32(sc, HDA_SSYNC) = streams;
        for (unsigned int i = sc->h_nsd; i-- > 0;)
                HDA_REG8(sc, hda_sdreg(sc, i) + HDA_SD_CTL) = i == 0 ?
                    HDA_CTL_RUN | HDA_CTL_IOCE | HDA_CTL_DEIE : HDA_CTL_RUN;
        HDA_REG32(sc, HDA_SSYNC) = 0;
        return 0;
}

static int
hda_stop(struct audio_device *dev)
{
        struct hda *sc = (struct hda *)dev;
        int error = 0;

        for (unsigned int i = 0; i < sc->h_nsd; i++)
                if (hda_sd_reset(sc, hda_sdreg(sc, i)) != 0)
                        error = ETIMEDOUT;
        hda_run(sc, 1u << sc->h_sdidx, 0);
        for (unsigned int i = 0; i < sc->h_nout; i++) {
                const struct hda_out *o = &sc->h_out[i];

                (void)hda_set(sc, o->ho_codec, o->ho_route.hr_nodes[
                    o->ho_route.hr_len - 1], HDA_SET_STREAM, 0);
        }
        return error;
}

static uint32_t
hda_pos(struct audio_device *dev, uint32_t *delay)
{
        struct hda *sc = (struct hda *)dev;
        uint32_t fifo = HDA_REG16(sc, sc->h_sd + HDA_SD_FIFOS);

        *delay = (fifo + 1) / dev->au_framebytes;
        return HDA_REG32(sc, sc->h_sd + HDA_SD_LPIB);
}

static void
hda_release(struct audio_device *dev __unused)
{
        /* Never: the controller is never taken away. */
}

static const struct audio_ops hda_ops = {
        hda_start, hda_stop, hda_pos, hda_setvol, hda_release
};

/* A stream's buffer completions (and errors). */
static void
hda_sd_intr(struct hda *sc, unsigned int sd, struct audio_device *dev)
{
        uint8_t status = HDA_REG8(sc, sd + HDA_SD_STS);

        HDA_REG8(sc, sd + HDA_SD_STS) = status;
        if ((status & HDA_STS_ERROR) != 0)
                printf("%s: stream error %#x\n", dev->au_name, status);
        if ((status & HDA_STS_BCIS) != 0)
                audio_period(dev);
}

static int
hda_intr(void *arg)
{
        struct hda *sc = arg;
        uint32_t status = HDA_REG32(sc, HDA_INTSTS);
        int ours = 0;

        if ((status & (1u << sc->h_sdidx)) != 0) {
                hda_sd_intr(sc, sc->h_sd, &sc->h_audio);
                ours = 1;
        }
        if (sc->h_in != NULL && (status & 1u) != 0) {
                hda_sd_intr(sc, sc->h_in->hi_sd, &sc->h_in->hi_audio);
                ours = 1;
        }
        return ours;
}

/* --- Recording. --- */

/*
 * Breadth first from the converter adc to the pin, through selectors
 * and mixers: the route, converter first.
 */
static int
hda_inpath(struct hda *sc, const struct hda_widgets *w,
    struct hda_route *route, unsigned int adc, unsigned int pin)
{
        uint8_t queue[HDA_NODES], parent[HDA_NODES], input[HDA_NODES];
        uint8_t depth[HDA_NODES];
        unsigned int tail = 1;

        memset(parent, UINT8_MAX, sizeof(parent));
        parent[adc] = queue[0] = (uint8_t)adc;
        depth[adc] = 0;
        for (unsigned int head = 0; head < tail; head++) {
                unsigned int node = queue[head], count;
                uint32_t cap = w->hw_caps[node];
                unsigned int type = HDA_W_TYPE(cap);
                uint8_t conns[HDA_NODES];

                if (node == pin) {
                        route->hr_len = depth[node] + 1;
                        for (unsigned int i = route->hr_len - 1; i > 0; i--) {
                                route->hr_nodes[i] = (uint8_t)node;
                                route->hr_select[i - 1] = input[node];
                                node = parent[node];
                        }
                        route->hr_nodes[0] = (uint8_t)adc;
                        route->hr_select[route->hr_len - 1] = 0;
                        return 1;
                }
                if (cap == UINT32_MAX || (cap & HDA_W_DIGITAL) != 0 ||
                    depth[node] + 1 == HDA_ROUTE_MAX ||
                    (cap & HDA_W_CONNS) == 0 ||
                    (type != HDA_W_MIXER && type != HDA_W_SELECTOR &&
                    node != adc))
                        continue;
                count = hda_connections(sc, w, node, conns);
                if ((cap & HDA_W_INAMP) != 0 && count > 16)
                        count = 16;
                for (unsigned int i = 0; i < count; i++) {
                        unsigned int next = conns[i];

                        if (parent[next] != UINT8_MAX)
                                continue;
                        parent[next] = (uint8_t)node;
                        input[next] = (uint8_t)i;
                        depth[next] = depth[node] + 1;
                        queue[tail++] = (uint8_t)next;
                }
        }
        return 0;
}

/*
 * The input's amplifier: the first with steps from the converter on,
 * an input amplifier (on its route's input) before an output one.
 */
static void
hda_input_amp(struct hda *sc, unsigned int codec, unsigned int fg,
    struct hda_input *in)
{
        const struct hda_route *r = &in->hn_route;

        for (unsigned int i = 0; i < r->hr_len; i++) {
                unsigned int node = r->hr_nodes[i];
                uint32_t cap = hda_param(sc, codec, node, HDA_PAR_WIDGET);

                if (cap == UINT32_MAX)
                        return;
                for (int out = 0; out < 2; out++) {
                        uint32_t amp;
                        int32_t steps, offset, size;

                        if ((cap & (out ? HDA_W_OUTAMP : HDA_W_INAMP)) == 0)
                                continue;
                        amp = hda_param(sc, codec,
                            (cap & HDA_W_AMPOV) != 0 ? node : fg,
                            out ? HDA_PAR_OUTAMP : HDA_PAR_INAMP);
                        if (amp == UINT32_MAX)
                                continue;
                        offset = (int32_t)(amp & 0x7f);
                        steps = (int32_t)((amp >> 8) & 0x7f);
                        size = (int32_t)(((amp >> 16) & 0x7f) + 1) * 25;
                        if (steps == 0 || offset > steps)
                                continue;
                        in->hn_volnode = node;
                        in->hn_volin = !out;
                        in->hn_volidx = r->hr_select[i];
                        in->hn_volmin = -offset * size;
                        in->hn_volstep = size;
                        in->hn_steps = (unsigned int)steps;
                        in->hn_ampmute = (amp & (1u << 31)) != 0;
                        return;
                }
        }
}

/*
 * The codec's inputs, microphones first, then line ins, each connected
 * and reaching one converter: the stereo 48 kHz one that reaches the
 * most.
 */
static void
hda_find_inputs(struct hda *sc, unsigned int codec)
{
        uint32_t groups = hda_param(sc, codec, 0, HDA_PAR_NODES);
        unsigned int start = (groups >> 16) & 0xff, count = groups & 0xff;

        for (unsigned int fg = start; fg < start + count && fg < HDA_NODES;
            fg++) {
                struct hda_widgets w = { .hw_codec = codec, .hw_fg = fg };
                struct hda_input best[HDA_INS], in[HDA_INS];
                unsigned int first, last, nbest = 0, bestadc = 0;
                uint32_t range;

                if ((hda_param(sc, codec, fg, HDA_PAR_FG) & 0xff) != 1)
                        continue;
                range = hda_param(sc, codec, fg, HDA_PAR_NODES);
                first = (range >> 16) & 0xff;
                last = first + (range & 0xff);
                if (first == 0 || last > HDA_NODES)
                        continue;
                memset(w.hw_caps, 0xff, sizeof(w.hw_caps));
                for (unsigned int n = first; n < last; n++)
                        w.hw_caps[n] = hda_param(sc, codec, n, HDA_PAR_WIDGET);
                for (unsigned int adc = first; adc < last; adc++) {
                        unsigned int nin = 0;

                        if (HDA_W_TYPE(w.hw_caps[adc]) != HDA_W_ADC ||
                            (w.hw_caps[adc] & HDA_W_DIGITAL) != 0 ||
                            hda_pcm_dac(sc, &w, adc) == 0)
                                continue;
                        for (int mic = 1; mic >= 0; mic--) {
                                for (unsigned int n = first; n < last &&
                                    nin < HDA_INS; n++) {
                                        uint32_t c, pin;

                                        if (HDA_W_TYPE(w.hw_caps[n]) !=
                                            HDA_W_PIN ||
                                            (w.hw_caps[n] &
                                            HDA_W_DIGITAL) != 0)
                                                continue;
                                        c = hda_get(sc, codec, n,
                                            HDA_GET_CONFIG << 8);
                                        pin = hda_param(sc, codec, n,
                                            HDA_PAR_PIN);
                                        if (c == UINT32_MAX ||
                                            pin == UINT32_MAX ||
                                            HDA_CFG_PORT(c) ==
                                            HDA_PORT_NONE ||
                                            HDA_CFG_DEV(c) != (mic ?
                                            HDA_DEV_MIC : HDA_DEV_LINEIN) ||
                                            (pin & HDA_PIN_IN) == 0)
                                                continue;
                                        memset(&in[nin], 0, sizeof(in[nin]));
                                        if (!hda_inpath(sc, &w,
                                            &in[nin].hn_route, adc, n))
                                                continue;
                                        in[nin].hn_mic = (unsigned int)mic;
                                        in[nin].hn_pincap = pin;
                                        in[nin].hn_jack =
                                            (pin & HDA_PIN_SENSE) != 0 &&
                                            HDA_CFG_PORT(c) == 0;
                                        hda_input_amp(sc, codec, fg,
                                            &in[nin]);
                                        nin++;
                                }
                        }
                        if (nin > nbest) {
                                memcpy(best, in, sizeof(best));
                                nbest = nin;
                                bestadc = adc;
                        }
                }
                if (nbest > 0) {
                        struct hda_in *hi = kmem_zalloc(sizeof(*hi),
                            KM_SLEEP);

                        hi->hi_sc = sc;
                        hi->hi_codec = codec;
                        hi->hi_fg = fg;
                        memcpy(hi->hi_in, best, sizeof(best));
                        hi->hi_nin = nbest;
                        hi->hi_pcm = hda_pcm_dac(sc, &w, bestadc);
                        sc->h_in = hi;
                        return;
                }
        }
}

/* Input in's level, at its nearest step. */
static int
hda_in_level(struct hda_in *hi, const struct hda_input *in)
{
        const struct audio_device *dev = &hi->hi_audio;
        int32_t step;
        unsigned int mute;

        if (in->hn_volnode == 0)
                return 0;
        step = (dev->au_vol.av_level - in->hn_volmin + in->hn_volstep / 2) /
            in->hn_volstep;
        if (step < 0 || dev->au_vol.av_level < in->hn_volmin)
                step = 0;
        if (step > (int32_t)in->hn_steps)
                step = (int32_t)in->hn_steps;
        mute = dev->au_vol.av_mute && in->hn_ampmute ? 0x80u : 0;
        return hda_verb(hi->hi_sc, hi->hi_codec, in->hn_volnode,
            HDA_SET_AMP | (in->hn_volin ? 0x7000u | in->hn_volidx << 8 :
            0xb000u) | mute | (unsigned int)step, NULL);
}

/* A microphone or line in a jack senses, else the first not in one. */
static unsigned int
hda_in_choose(struct hda_in *hi)
{
        unsigned int fixed = HDA_INS;

        for (unsigned int i = 0; i < hi->hi_nin; i++) {
                const struct hda_input *in = &hi->hi_in[i];
                struct hda_out probe;

                if (!in->hn_jack) {
                        if (fixed == HDA_INS)
                                fixed = i;
                        continue;
                }
                memset(&probe, 0, sizeof(probe));
                probe.ho_codec = hi->hi_codec;
                probe.ho_pincap = in->hn_pincap;
                probe.ho_route.hr_nodes[0] =
                    in->hn_route.hr_nodes[in->hn_route.hr_len - 1];
                if (hda_sense(hi->hi_sc, &probe))
                        return i;
        }
        return fixed != HDA_INS ? fixed : 0;
}

static int
hda_in_start(struct audio_device *dev)
{
        struct hda_in *hi = (struct hda_in *)dev;
        struct hda *sc = hi->hi_sc;
        unsigned int codec = hi->hi_codec, fg = hi->hi_fg, sd = hi->hi_sd;
        uint16_t fmt = dev->au_params.ap_format.af_encoding == AUDIO_S32LE ?
            ((hi->hi_pcm & HDA_PCM_32) != 0 ? HDA_FMT_S32LE : HDA_FMT_S24LE) :
            HDA_FMT_S16LE;
        const struct hda_input *in;
        const struct hda_route *r;
        unsigned int pin, ctl;
        int error;

        if ((error = hda_sd_reset(sc, sd)) != 0)
                return error;
        hi->hi_cur = hda_in_choose(hi);
        in = &hi->hi_in[hi->hi_cur];
        r = &in->hn_route;
        pin = r->hr_nodes[r->hr_len - 1];
        if (hda_set(sc, codec, fg, HDA_SET_POWER, 0) != 0)
                return EIO;
        delay(1);
        for (unsigned int i = 0; i < r->hr_len; i++) {
                unsigned int node = r->hr_nodes[i], sel = r->hr_select[i];
                uint32_t cap = hda_param(sc, codec, node, HDA_PAR_WIDGET);

                if (cap == UINT32_MAX)
                        return EIO;
                if ((cap & HDA_W_POWER) != 0 &&
                    hda_set(sc, codec, node, HDA_SET_POWER, 0) != 0)
                        return EIO;
                if (i + 1 < r->hr_len && (cap & HDA_W_CONNS) != 0 &&
                    HDA_W_TYPE(cap) != HDA_W_MIXER &&
                    hda_set(sc, codec, node, HDA_SET_SELECT, sel) != 0)
                        return EIO;
                if ((cap & HDA_W_INAMP) != 0 &&
                    hda_amp(sc, codec, fg, node, sel, 0, cap) != 0)
                        return EIO;
                if ((cap & HDA_W_OUTAMP) != 0 &&
                    hda_amp(sc, codec, fg, node, 0, 1, cap) != 0)
                        return EIO;
        }
        ctl = 0x20;                     /* input on */
        if (in->hn_mic)
                ctl |= (in->hn_pincap & HDA_PIN_VREF80) != 0 ? 4 :
                    (in->hn_pincap & HDA_PIN_VREF50) != 0 ? 1 : 0;
        if (hda_set(sc, codec, pin, HDA_SET_PIN, ctl) != 0 ||
            hda_in_level(hi, in) != 0 ||
            hda_verb(sc, codec, r->hr_nodes[0], HDA_SET_FORMAT | fmt,
            NULL) != 0 ||
            hda_set(sc, codec, r->hr_nodes[0], HDA_SET_STREAM,
            (unsigned int)hi->hi_tag << 4) != 0)
                return EIO;
        memset(hi->hi_bdlva, 0, PAGESIZE);
        for (unsigned int i = 0; i < dev->au_params.ap_periods; i++) {
                hi->hi_bdlva[4 * i] = (uint32_t)(dev->au_ringpa +
                    (paddr_t)i * dev->au_periodbytes);
                hi->hi_bdlva[4 * i + 2] = dev->au_periodbytes;
                hi->hi_bdlva[4 * i + 3] = 1;
        }
        membar_producer();
        HDA_REG32(sc, sd + HDA_SD_BDPL) = (uint32_t)hi->hi_bdlpa;
        HDA_REG32(sc, sd + HDA_SD_BDPU) = 0;
        HDA_REG32(sc, sd + HDA_SD_CBL) = dev->au_ringbytes;
        HDA_REG16(sc, sd + HDA_SD_LVI) =
            (uint16_t)(dev->au_params.ap_periods - 1);
        HDA_REG16(sc, sd + HDA_SD_FMT) = fmt;
        HDA_REG8(sc, sd + HDA_SD_TAG) = (uint8_t)(hi->hi_tag << 4);
        HDA_REG8(sc, sd + HDA_SD_STS) = HDA_STS_BCIS | HDA_STS_ERROR;
        hda_run(sc, 1u, 1);
        HDA_REG8(sc, sd + HDA_SD_CTL) = HDA_CTL_RUN | HDA_CTL_IOCE |
            HDA_CTL_DEIE;
        return 0;
}

static int
hda_in_stop(struct audio_device *dev)
{
        struct hda_in *hi = (struct hda_in *)dev;
        struct hda *sc = hi->hi_sc;
        const struct hda_route *r = &hi->hi_in[hi->hi_cur].hn_route;
        int error = hda_sd_reset(sc, hi->hi_sd);

        hda_run(sc, 1u, 0);
        (void)hda_set(sc, hi->hi_codec, r->hr_nodes[0], HDA_SET_STREAM, 0);
        (void)hda_set(sc, hi->hi_codec, r->hr_nodes[r->hr_len - 1],
            HDA_SET_PIN, 0);
        return error;
}

static uint32_t
hda_in_pos(struct audio_device *dev, uint32_t *delay)
{
        struct hda_in *hi = (struct hda_in *)dev;
        struct hda *sc = hi->hi_sc;
        uint32_t fifo = HDA_REG16(sc, hi->hi_sd + HDA_SD_FIFOS);

        *delay = (fifo + 1) / dev->au_framebytes;
        return HDA_REG32(sc, hi->hi_sd + HDA_SD_LPIB);
}

static int
hda_in_setvol(struct audio_device *dev)
{
        struct hda_in *hi = (struct hda_in *)dev;

        if ((dev->au_flags & AUDIO_HASVOL) == 0)
                return ENOTSUP;
        return hda_in_level(hi, &hi->hi_in[hi->hi_cur]) != 0 ? EIO : 0;
}

static const struct audio_ops hda_in_ops = {
        hda_in_start, hda_in_stop, hda_in_pos, hda_in_setvol, hda_release
};

/* The recording device's ring, descriptor list and limits. */
static int
hda_in_init(struct hda *sc, unsigned int iss, unsigned int tag)
{
        struct hda_in *hi = sc->h_in;
        struct audio_device *dev = &hi->hi_audio;
        struct pci_dev *pd = sc->h_pci;
        const struct hda_input *first = &hi->hi_in[0];
        int error;

        if (iss == 0)
                return ENXIO;
        hi->hi_sd = HDA_SD_BASE;        /* the first input stream */
        hi->hi_tag = (uint8_t)tag;
        dev->au_name = "hda-in";
        dev->au_ops = &hda_in_ops;
        dev->au_flags = AUDIO_CAPTURE;
        dev->au_formats[0].af_encoding = AUDIO_S16LE;
        dev->au_formats[0].af_rate = 48000;
        dev->au_formats[0].af_channels = 2;
        dev->au_nformats = 1;
        if ((hi->hi_pcm & (HDA_PCM_24 | HDA_PCM_32)) != 0) {
                dev->au_formats[1] = dev->au_formats[0];
                dev->au_formats[1].af_encoding = AUDIO_S32LE;
                dev->au_nformats = 2;
        }
        dev->au_align = 128 / 4;
        dev->au_minperiods = 2;
        dev->au_maxperiods = 32;
        if (first->hn_volnode != 0) {
                dev->au_flags |= AUDIO_HASVOL |
                    (first->hn_ampmute ? AUDIO_HASMUTE : 0);
                dev->au_volmin = first->hn_volmin;
                dev->au_volmax = first->hn_volmin +
                    (int32_t)first->hn_steps * first->hn_volstep;
                dev->au_volstep = first->hn_volstep;
                dev->au_vol.av_level = dev->au_volmax < 0 ?
                    dev->au_volmax : 0;
        }
        if ((error = audio_ring_alloc(dev)) != 0)
                return error;
        hi->hi_bdl = page_alloc(0, PA_ZERO | PA_DMA32);
        if (hi->hi_bdl == NULL) {
                page_free(dev->au_ring, AUDIO_RING_ORDER);
                return ENOMEM;
        }
        hi->hi_bdlva = page_to_kva(hi->hi_bdl);
        hi->hi_bdlpa = page_to_pa(hi->hi_bdl);
        if ((error = pci_dma_load(pd, hi->hi_bdlpa, PAGESIZE)) == 0 &&
            (error = pci_dma_load(pd, dev->au_ringpa, AUDIO_RING_BYTES)) != 0)
                pci_dma_unload(pd, hi->hi_bdlpa, PAGESIZE);
        if (error != 0) {
                page_free(hi->hi_bdl, 0);
                page_free(dev->au_ring, AUDIO_RING_ORDER);
        }
        return error;
}

static int
hda_match(const struct pci_dev *pd)
{
        return pd->pd_class == 0x04 && pd->pd_subclass == 0x03;
}

/* The level's range: the first output's with an amplifier. */
static void
hda_volume(struct hda *sc)
{
        struct audio_device *dev = &sc->h_audio;

        for (unsigned int i = 0; i < sc->h_nout; i++) {
                const struct hda_out *o = &sc->h_out[i];

                if (o->ho_volnode == 0)
                        continue;
                dev->au_flags = AUDIO_HASVOL |
                    (o->ho_ampmute ? AUDIO_HASMUTE : 0);
                dev->au_volmin = o->ho_volmin;
                dev->au_volmax = o->ho_volmin +
                    (int32_t)o->ho_steps * o->ho_volstep;
                dev->au_volstep = o->ho_volstep;
                dev->au_vol.av_level = 0;
                if (dev->au_volmax < 0)
                        dev->au_vol.av_level = dev->au_volmax;
                return;
        }
}

/*
 * A stream for each codec with outputs, in the order found, as far as
 * the controller has output streams; outputs past that are left out.
 */
static void
hda_streams(struct hda *sc, unsigned int oss)
{
        unsigned int codecs[HDA_OUTS], n = 0, kept = 0;

        for (unsigned int i = 0; i < sc->h_nout; i++) {
                struct hda_out *o = &sc->h_out[i];
                unsigned int s;

                for (s = 0; s < n && codecs[s] != o->ho_codec; s++)
                        continue;
                if (s == n && n < oss)
                        codecs[n++] = o->ho_codec;
                if (s == n) {
                        printf("hda: codec %u: no output stream left\n",
                            o->ho_codec);
                        continue;
                }
                o->ho_stream = s;
                sc->h_out[kept++] = *o;
        }
        sc->h_nout = kept;
        sc->h_nsd = n;
}

/* 24 or 32 bits, if every output's converter has them. */
static uint16_t
hda_fmt32(const struct hda *sc)
{
        uint32_t all = UINT32_MAX;

        for (unsigned int i = 0; i < sc->h_nout; i++)
                all &= sc->h_out[i].ho_pcm;
        return (all & HDA_PCM_32) != 0 ? HDA_FMT_S32LE :
            (all & HDA_PCM_24) != 0 ? HDA_FMT_S24LE : 0;
}

/* The ring and descriptor list, the interrupt, and the audio device. */
static int
hda_audio_init(struct hda *sc)
{
        struct audio_device *dev = &sc->h_audio;
        struct pci_dev *pd = sc->h_pci;
        int error;

        dev->au_name = "hda";
        dev->au_ops = &hda_ops;
        dev->au_formats[0].af_encoding = AUDIO_S16LE;
        dev->au_formats[0].af_rate = 48000;
        dev->au_formats[0].af_channels = 2;
        dev->au_nformats = 1;
        if ((sc->h_fmt32 = hda_fmt32(sc)) != 0) {
                dev->au_formats[1] = dev->au_formats[0];
                dev->au_formats[1].af_encoding = AUDIO_S32LE;
                dev->au_nformats = 2;
        }
        dev->au_align = 128 / 4;        /* a descriptor's bytes: 128s */
        dev->au_minperiods = 2;
        dev->au_maxperiods = 32;
        hda_volume(sc);
        if ((error = audio_ring_alloc(dev)) != 0)
                return error;
        sc->h_bdl = page_alloc(0, PA_ZERO | PA_DMA32);
        if (sc->h_bdl == NULL) {
                page_free(dev->au_ring, AUDIO_RING_ORDER);
                return ENOMEM;
        }
        sc->h_bdlva = page_to_kva(sc->h_bdl);
        sc->h_bdlpa = page_to_pa(sc->h_bdl);
        if ((error = pci_dma_load(pd, sc->h_bdlpa, PAGESIZE)) == 0 &&
            (error = pci_dma_load(pd, dev->au_ringpa, AUDIO_RING_BYTES)) != 0)
                pci_dma_unload(pd, sc->h_bdlpa, PAGESIZE);
        if (error != 0) {
                page_free(sc->h_bdl, 0);
                page_free(dev->au_ring, AUDIO_RING_ORDER);
                return error;
        }
        if (pci_msi_establish(pd, 0, hda_intr, sc, "hda") == NULL &&
            pci_intx_establish(pd, 0, hda_intr, sc, "hda") == NULL) {
                printf("hda: no interrupt\n");
                return ENXIO;           /* the DMA memory stays loaded */
        }
        return 0;
}

static int
hda_attach(struct pci_dev *pd)
{
        struct hda *sc;
        void *regs = pci_map_bar(pd, 0, 0, PAGESIZE);
        uint32_t cmd;
        uint16_t cap, codecs = 0;
        int error = ETIMEDOUT;

        if (regs == NULL)
                return ENXIO;
        sc = kmem_zalloc(sizeof(*sc), KM_SLEEP);
        sc->h_regs = regs;
        sc->h_pci = pd;
        mutex_init(&sc->h_verb, "hdaverb");
        mutex_init(&sc->h_lock, "hda");
        cmd = pci_conf_read(pd, PCI_COMMAND_STATUS_REG, 2);
        pci_conf_write(pd, PCI_COMMAND_STATUS_REG, 2,
            (cmd | PCI_COMMAND_MEM) & ~PCI_COMMAND_MASTER);
        HDA_REG32(sc, HDA_INTCTL) = 0;
        HDA_REG32(sc, HDA_GCTL) = 0;
        if (hda_wait8(sc, HDA_GCTL, 1, 0) != 0)
                goto fail;
        drv_usecwait(100);
        HDA_REG32(sc, HDA_GCTL) = 1;
        if (hda_wait8(sc, HDA_GCTL, 1, 1) != 0)
                goto fail;
        drv_usecwait(1000);
        for (int i = 0; i < HZ / 10; i++) {
                codecs = HDA_REG16(sc, HDA_STATESTS) & 0x7fff;
                if (codecs != 0)
                        break;
                delay(1);
        }
        HDA_REG8(sc, HDA_CORBCTL) = 0;
        HDA_REG8(sc, HDA_RIRBCTL) = 0;
        HDA_REG32(sc, HDA_DPLBASE) = 0;
        HDA_REG32(sc, HDA_DPUBASE) = 0;
        cap = HDA_REG16(sc, HDA_GCAP);
        sc->h_sdidx = (cap >> 8) & 0xf;  /* the input streams come first */
        sc->h_sd = HDA_SD_BASE + sc->h_sdidx * HDA_SD_SIZE;
        error = ENXIO;
        if (codecs == 0 || (cap >> 12) == 0)
                goto fail;
        HDA_REG16(sc, HDA_STATESTS) = codecs;
        for (unsigned int codec = 0; codec < 15; codec++) {
                uint32_t vendor;

                if ((codecs & (1u << codec)) == 0)
                        continue;
                vendor = hda_param(sc, codec, 0, HDA_PAR_VENDOR);
                if (vendor == 0 || vendor == UINT32_MAX)
                        continue;
                printf("hda: %04x:%04x, codec %u %08x\n", pd->pd_vendor,
                    pd->pd_device, codec, vendor);
                hda_find_outputs(sc, codec);
                if (sc->h_in == NULL)
                        hda_find_inputs(sc, codec);
        }
        hda_streams(sc, cap >> 12);
        if (sc->h_nout == 0)
                goto fail;
        error = hda_audio_init(sc);
        if (error != 0)
                goto fail;
        pd->pd_softc = sc;
        for (unsigned int i = 0; i < sc->h_nout; i++) {
                static const char *const kinds[] = {
                        "line out", "speaker", "headphones"
                };
                const struct hda_out *o = &sc->h_out[i];

                printf("hda: codec %u pin %u (%s%s) to converter %u\n",
                    o->ho_codec, o->ho_route.hr_nodes[0], kinds[o->ho_kind],
                    o->ho_jack ? ", sensed" : "",
                    o->ho_route.hr_nodes[o->ho_route.hr_len - 1]);
        }
        printf("hda: PCM out, 16%s bits\n", sc->h_fmt32 == HDA_FMT_S32LE ?
            " and 32" : sc->h_fmt32 == HDA_FMT_S24LE ? " and 24" : "");
        mutex_lock(&sc->h_lock);
        hda_automute(sc);
        mutex_unlock(&sc->h_lock);
        /* The jacks looked at only if there are speakers to quiet. */
        for (unsigned int i = 0, jack = 0, speaker = 0; i < sc->h_nout; i++) {
                jack |= sc->h_out[i].ho_jack;
                speaker |= sc->h_out[i].ho_kind == HDA_SPEAKER;
                if (jack && speaker) {
                        if (kthread_create(hda_jacks, sc, PRI_KERNEL,
                            "hdajacks") == NULL)
                                printf("hda: no jack thread\n");
                        break;
                }
        }
        if (audio_register(&sc->h_audio) != 0)
                printf("hda: not registered\n");
        if (sc->h_in != NULL) {
                struct hda_in *hi = sc->h_in;

                /* Not a tag an output stream has. */
                error = hda_in_init(sc, (cap >> 8) & 0xf,
                    sc->h_nsd < 15 ? 15 : 1);
                if (error != 0) {
                        printf("hda-in: not set up (%d)\n", error);
                        sc->h_in = NULL;
                        kmem_free(hi, sizeof(*hi));
                        return 0;
                }
                for (unsigned int i = 0; i < hi->hi_nin; i++) {
                        const struct hda_route *r = &hi->hi_in[i].hn_route;

                        printf("hda-in: codec %u pin %u (%s%s) from "
                            "converter %u\n", hi->hi_codec,
                            r->hr_nodes[r->hr_len - 1],
                            hi->hi_in[i].hn_mic ? "microphone" : "line in",
                            hi->hi_in[i].hn_jack ? ", sensed" : "",
                            r->hr_nodes[0]);
                }
                if (audio_register(&hi->hi_audio) != 0)
                        printf("hda-in: not registered\n");
        }
        return 0;

fail:
        printf("hda: no usable analog output (%d)\n", error);
        HDA_REG32(sc, HDA_GCTL) = 0;
        pci_conf_write(pd, PCI_COMMAND_STATUS_REG, 2, cmd & ~PCI_COMMAND_MASTER);
        kva_unmap_phys(regs, PAGESIZE);
        kmem_free(sc, sizeof(*sc));
        return error;
}

const struct pci_driver hda_pci_driver = {
        "hda", hda_match, hda_attach, NULL
};
