/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

/* Intel High Definition Audio with an analog PCM output path. */

#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/systm.h>

#include <machine/atomic.h>
#include <machine/param.h>

#include <vm/kva.h>

#include "dev/audio/audio.h"

#define HDA_GCAP        0x00
#define HDA_GCTL        0x08
#define HDA_STATESTS    0x0e
#define HDA_INTCTL      0x20
#define HDA_CORBCTL     0x4c
#define HDA_RIRBCTL     0x5c
#define HDA_ICOI        0x60
#define HDA_ICII        0x64
#define HDA_ICIS        0x68
#define HDA_DPLBASE     0x70
#define HDA_DPUBASE     0x74

#define HDA_IC_BUSY     0x01
#define HDA_IC_VALID    0x02
#define HDA_CTL_RESET   0x01
#define HDA_CTL_RUN     0x02

#define HDA_SD_CTL      0x00
#define HDA_SD_TAG      0x02
#define HDA_SD_STS      0x03
#define HDA_SD_CBL      0x08
#define HDA_SD_LVI      0x0c
#define HDA_SD_FMT      0x12
#define HDA_SD_BDPL     0x18
#define HDA_SD_BDPU     0x1c
#define HDA_SD_BASE     0x80
#define HDA_SD_SIZE     0x20
#define HDA_STS_BCIS    0x04
#define HDA_STS_ERROR   0x18
#define HDA_FMT_S16LE   0x0011          /* 48 kHz, 16 bits, two channels */
#define HDA_STREAM_TAG  1

#define HDA_GET_PARAM   0xf00
#define HDA_GET_CONNS   0xf02
#define HDA_GET_CONFIG  0xf1c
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
#define HDA_W_MIXER     2
#define HDA_W_SELECTOR  3
#define HDA_W_PIN       4
#define HDA_PIN_OUT     (1u << 4)
#define HDA_PIN_HP      (1u << 3)
#define HDA_PIN_EAPD    (1u << 16)

#define HDA_NODES       128
#define HDA_ROUTE_MAX   8
#define HDA_REG8(s, r)  (*(volatile uint8_t *)((s)->h_regs + (r)))
#define HDA_REG16(s, r) (*(volatile uint16_t *)((s)->h_regs + (r)))
#define HDA_REG32(s, r) (*(volatile uint32_t *)((s)->h_regs + (r)))

struct hda_route {
        uint8_t hr_nodes[HDA_ROUTE_MAX];  /* pin to converter */
        uint8_t hr_select[HDA_ROUTE_MAX];
        unsigned int hr_len;
};

struct hda {
        struct audio_device h_audio;
        struct pci_dev *h_pci;
        volatile uint8_t *h_regs;
        unsigned int h_sd;
        unsigned int h_codec;
        unsigned int h_fg;
        struct hda_route h_route;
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
        if ((HDA_REG16(sc, HDA_ICIS) & HDA_IC_BUSY) != 0)
                return ETIMEDOUT;
        HDA_REG16(sc, HDA_ICIS) = HDA_IC_VALID;
        HDA_REG32(sc, HDA_ICOI) = (codec << 28) | (node << 20) | cmd;
        HDA_REG16(sc, HDA_ICIS) = HDA_IC_BUSY;
        for (int i = 0; i < 1000; i++) {
                if ((HDA_REG16(sc, HDA_ICIS) & (HDA_IC_BUSY | HDA_IC_VALID)) ==
                    HDA_IC_VALID) {
                        if (response != NULL)
                                *response = HDA_REG32(sc, HDA_ICII);
                        return 0;
                }
                drv_usecwait(10);
        }
        return ETIMEDOUT;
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

static int
hda_pcm_dac(struct hda *sc, const struct hda_widgets *w, unsigned int node)
{
        unsigned int src = (w->hw_caps[node] & HDA_W_FMTOV) != 0 ?
            node : w->hw_fg;
        uint32_t pcm = hda_param(sc, w->hw_codec, src, HDA_PAR_PCM);
        uint32_t fmt = hda_param(sc, w->hw_codec, src, HDA_PAR_FORMATS);
        const uint32_t need = (1u << 6) | (1u << 17);

        return (w->hw_caps[node] & HDA_W_STEREO) != 0 &&
            pcm != UINT32_MAX && fmt != UINT32_MAX &&
            (pcm & need) == need && (fmt & 1) != 0;
}

/* Breadth first, so a long or cyclic path cannot hide a nearby DAC. */
static int
hda_path(struct hda *sc, const struct hda_widgets *w, struct hda_route *route,
    unsigned int pin)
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
                if (type == HDA_W_DAC && hda_pcm_dac(sc, w, node)) {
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

static void
hda_find_route(struct hda *sc, unsigned int codec)
{
        uint32_t groups = hda_param(sc, codec, 0, HDA_PAR_NODES);
        unsigned int start = (groups >> 16) & 0xff, count = groups & 0xff;

        for (unsigned int fg = start; fg < start + count && fg < HDA_NODES;
            fg++) {
                struct hda_widgets w = { .hw_codec = codec, .hw_fg = fg };
                uint32_t range;
                unsigned int first, last;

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

                /* Prefer a line output, then a speaker, then headphones. */
                for (unsigned int type = 0; type <= 2; type++) {
                        for (unsigned int n = first; n < last; n++) {
                                struct hda_route route = { 0 };
                                uint32_t config, pin;

                                if (HDA_W_TYPE(w.hw_caps[n]) != HDA_W_PIN)
                                        continue;
                                config = hda_get(sc, codec, n,
                                    HDA_GET_CONFIG << 8);
                                if ((config >> 30) == 1 ||
                                    ((config >> 20) & 0x0f) != type)
                                        continue;
                                pin = hda_param(sc, codec, n, HDA_PAR_PIN);
                                if (pin == UINT32_MAX || (pin & HDA_PIN_OUT) == 0)
                                        continue;
                                if (hda_path(sc, &w, &route, n)) {
                                        sc->h_codec = codec;
                                        sc->h_fg = fg;
                                        sc->h_route = route;
                                        return;
                                }
                        }
                }
        }
}

static int
hda_set(struct hda *sc, unsigned int node, unsigned int verb, unsigned int data)
{
        return hda_verb(sc, sc->h_codec, node, (verb << 8) | data, NULL);
}

static int
hda_amp(struct hda *sc, unsigned int node, unsigned int index, int out,
    uint32_t cap)
{
        unsigned int source = (cap & HDA_W_AMPOV) != 0 ? node : sc->h_fg;
        uint32_t amp = hda_param(sc, sc->h_codec, source,
            out ? HDA_PAR_OUTAMP : HDA_PAR_INAMP);
        unsigned int value = (out ? 0xb000 : 0x7000 | (index << 8)) |
            (amp & 0x7f);

        if (amp == UINT32_MAX)
                return EIO;
        return hda_verb(sc, sc->h_codec, node, HDA_SET_AMP | value, NULL);
}

static int
hda_route_enable(struct hda *sc)
{
        const struct hda_route *r = &sc->h_route;
        unsigned int pin = r->hr_nodes[0], dac = r->hr_nodes[r->hr_len - 1];
        uint32_t pincap = hda_param(sc, sc->h_codec, pin, HDA_PAR_PIN);
        int error = hda_set(sc, sc->h_fg, HDA_SET_POWER, 0);

        if (error != 0 || pincap == UINT32_MAX)
                return EIO;
        delay(1);                       /* allow the function group to power up */
        for (unsigned int i = 0; i < r->hr_len; i++) {
                unsigned int node = r->hr_nodes[i], sel = r->hr_select[i];
                uint32_t cap = hda_param(sc, sc->h_codec, node, HDA_PAR_WIDGET);

                if (cap == UINT32_MAX)
                        return EIO;
                if ((cap & HDA_W_POWER) != 0 &&
                    hda_set(sc, node, HDA_SET_POWER, 0) != 0)
                        return EIO;
                if ((cap & HDA_W_CONNS) != 0 && HDA_W_TYPE(cap) != HDA_W_MIXER &&
                    hda_set(sc, node, HDA_SET_SELECT, sel) != 0)
                        return EIO;
                if ((cap & HDA_W_INAMP) != 0 && hda_amp(sc, node, sel, 0, cap) != 0)
                        return EIO;
                if ((cap & HDA_W_OUTAMP) != 0 && hda_amp(sc, node, 0, 1, cap) != 0)
                        return EIO;
        }
        if (hda_set(sc, pin, HDA_SET_PIN, (pincap & HDA_PIN_HP) != 0 ?
            0xc0 : 0x40) != 0 ||
            ((pincap & HDA_PIN_EAPD) != 0 &&
            hda_set(sc, pin, HDA_SET_EAPD, 2) != 0) ||
            hda_verb(sc, sc->h_codec, dac, HDA_SET_FORMAT | HDA_FMT_S16LE,
            NULL) != 0)
                return EIO;
        return hda_set(sc, dac, HDA_SET_STREAM, HDA_STREAM_TAG << 4);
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

static int
hda_sd_reset(struct hda *sc)
{
        unsigned int ctl = sc->h_sd + HDA_SD_CTL;

        HDA_REG8(sc, ctl) = 0;
        if (hda_wait8(sc, ctl, HDA_CTL_RUN, 0) != 0)
                return ETIMEDOUT;
        HDA_REG8(sc, ctl) = HDA_CTL_RESET;
        if (hda_wait8(sc, ctl, HDA_CTL_RESET, HDA_CTL_RESET) != 0)
                return ETIMEDOUT;
        HDA_REG8(sc, ctl) = 0;
        return hda_wait8(sc, ctl, HDA_CTL_RESET, 0);
}

static int
hda_tone(struct audio_device *dev)
{
        struct hda *sc = (struct hda *)dev;
        unsigned int sd = sc->h_sd;
        unsigned int dac = sc->h_route.hr_nodes[sc->h_route.hr_len - 1];
        struct audio_dma dma;
        uint32_t *bd;
        int error = hda_sd_reset(sc);

        if (error == 0)
                error = audio_dma_alloc(sc->h_pci, &dma);
        if (error != 0)
                return error;
        bd = (uint32_t *)dma.ad_va;
        for (unsigned int i = 0; i < AUDIO_PERIODS; i++) {
                bd[4 * i] = (uint32_t)(dma.ad_pa + (i + 1) * PAGESIZE);
                bd[4 * i + 2] = PAGESIZE;
        }
        /* Stop during the silence at the end of the cyclic list. */
        bd[4 * (AUDIO_TONE_PERIODS + 1) + 3] = 1;
        membar_producer();
        HDA_REG32(sc, sd + HDA_SD_BDPL) = (uint32_t)dma.ad_pa;
        HDA_REG32(sc, sd + HDA_SD_BDPU) = 0;
        HDA_REG32(sc, sd + HDA_SD_CBL) = AUDIO_PERIODS * PAGESIZE;
        HDA_REG16(sc, sd + HDA_SD_LVI) = AUDIO_PERIODS - 1;
        HDA_REG16(sc, sd + HDA_SD_FMT) = HDA_FMT_S16LE;
        HDA_REG8(sc, sd + HDA_SD_TAG) = HDA_STREAM_TAG << 4;
        HDA_REG8(sc, sd + HDA_SD_STS) = HDA_STS_BCIS | HDA_STS_ERROR;
        error = hda_route_enable(sc);
        if (error != 0)
                goto out;
        audio_busmaster(sc->h_pci, 1);
        HDA_REG8(sc, sd + HDA_SD_CTL) = HDA_CTL_RUN;
        error = ETIMEDOUT;
        for (int i = 0; i < 2 * HZ; i++) {
                uint8_t status = HDA_REG8(sc, sd + HDA_SD_STS);

                if ((status & HDA_STS_ERROR) != 0) {
                        error = EIO;
                        break;
                }
                if ((status & HDA_STS_BCIS) != 0) {
                        error = 0;
                        break;
                }
                delay(1);
        }
out:
        if (hda_sd_reset(sc) != 0) {
                /* Keep its DMA memory pinned until the failed test halts. */
                audio_busmaster(sc->h_pci, 0);
                return EIO;
        }
        audio_dma_free(sc->h_pci, &dma);
        (void)hda_set(sc, dac, HDA_SET_STREAM, 0);
        return error;
}

static int
hda_match(const struct pci_dev *pd)
{
        return pd->pd_vendor == 0x8086 && pd->pd_class == 0x04 &&
            pd->pd_subclass == 0x03;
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
        sc->h_sd = HDA_SD_BASE + ((cap >> 8) & 0xf) * HDA_SD_SIZE;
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
                printf("hda: Intel %04x, codec %u %08x\n",
                    pd->pd_device, codec, vendor);
                if (sc->h_route.hr_len == 0)
                        hda_find_route(sc, codec);
        }
        if (sc->h_route.hr_len == 0)
                goto fail;
        sc->h_audio.au_name = "hda";
        sc->h_audio.au_tone = hda_tone;
        audio_register(&sc->h_audio);
        pd->pd_softc = sc;
        printf("hda: codec %u pin %u to converter %u, PCM out\n",
            sc->h_codec, sc->h_route.hr_nodes[0],
            sc->h_route.hr_nodes[sc->h_route.hr_len - 1]);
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
