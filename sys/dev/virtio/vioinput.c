/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * Virtio input devices: keyboards, mice and tablets, each a
 * /dev/input/eventN (dev/input/evdev.c). The device describes itself
 * through its configuration space, asked by writing a selector and a
 * subselector and reading the answer: its name, its ids, its
 * properties, which events of each type it sends, and each absolute
 * axis's range. Its events, eight bytes each (type, code, value), are
 * evdev's own; a SYN_REPORT ends a frame. They come on the event queue,
 * whose buffers the completion hands to evdev and a kernel thread gives
 * back to the device. The status queue (LEDs set by the host's
 * clients) is not used, and the console does not read these keyboards.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/evdev.h>
#include <sys/input.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/synch.h>
#include <sys/systm.h>

#include "dev/virtio/virtioreg.h"
#include "dev/virtio/virtiovar.h"

/* Configuration space. */
#define VIRTIO_INPUT_CFG_SELECT         0
#define VIRTIO_INPUT_CFG_SUBSEL         1
#define VIRTIO_INPUT_CFG_SIZE           2
#define VIRTIO_INPUT_CFG_U              8       /* 128 bytes */

#define VIRTIO_INPUT_CFG_ID_NAME        0x01
#define VIRTIO_INPUT_CFG_ID_DEVIDS      0x03
#define VIRTIO_INPUT_CFG_PROP_BITS      0x10
#define VIRTIO_INPUT_CFG_EV_BITS        0x11
#define VIRTIO_INPUT_CFG_ABS_INFO       0x12

#define VIOINPUT_NBUF   64              /* event buffers given to the device */

struct vioinput_event {
        uint16_t        type;
        uint16_t        code;
        uint32_t        value;
};

CTASSERT(sizeof(struct vioinput_event) == 8);

struct vioinput_softc;

/* A buffer: the event first, so that it never crosses a page. */
struct vioinput_buf {
        struct vioinput_event vb_ev;
        struct vioinput_softc *vb_sc;
        unsigned int    vb_index;
};

struct vioinput_softc {
        struct virtio_softc *vi_virtio;
        struct virtqueue *vi_vq;
        struct evdev    vi_ev;
        struct sema     vi_refill;      /* buffers to give back */
        volatile uint64_t vi_done;      /* which, by bit */
        struct vioinput_buf vi_buf[VIOINPUT_NBUF];
};

CTASSERT(VIOINPUT_NBUF <= 64);

/* Ask the configuration space; the answer's size, 0 for none. */
static unsigned int
vi_select(struct virtio_softc *sc, unsigned int sel, unsigned int subsel)
{
        virtio_cfg_write(sc, VIRTIO_INPUT_CFG_SELECT, 1, sel);
        virtio_cfg_write(sc, VIRTIO_INPUT_CFG_SUBSEL, 1, subsel);
        return virtio_cfg_read(sc, VIRTIO_INPUT_CFG_SIZE, 1);
}

static uint8_t
vi_byte(struct virtio_softc *sc, unsigned int i)
{
        return (uint8_t)virtio_cfg_read(sc, VIRTIO_INPUT_CFG_U + (int)i, 1);
}

static uint32_t
vi_word(struct virtio_softc *sc, unsigned int i)
{
        return virtio_cfg_read(sc, VIRTIO_INPUT_CFG_U + (int)i, 4);
}

/* Each code of type the device sends, as a bitmap: given to evdev. */
static int
vi_events(struct vioinput_softc *vi, unsigned int type)
{
        struct virtio_softc *sc = vi->vi_virtio;
        unsigned int size = vi_select(sc, VIRTIO_INPUT_CFG_EV_BITS, type);
        int any = 0;

        for (unsigned int byte = 0; byte < size && byte < 128; byte++) {
                uint8_t bits = vi_byte(sc, byte);

                for (unsigned int bit = 0; bit < 8; bit++) {
                        unsigned int code = byte * 8 + bit;

                        if ((bits & (1u << bit)) == 0)
                                continue;
                        any = 1;
                        if (type != EV_ABS) {
                                evdev_support(&vi->vi_ev, type, code);
                                continue;
                        }
                        if (vi_select(sc, VIRTIO_INPUT_CFG_ABS_INFO,
                            code) >= 20)
                                evdev_abs(&vi->vi_ev, code,
                                    (int32_t)vi_word(sc, 0),
                                    (int32_t)vi_word(sc, 4),
                                    (int32_t)vi_word(sc, 16));
                }
        }
        return any;
}

/*
 * Completion: from the queue's interrupt thread, with vq_lock held. The
 * event goes to evdev (which takes only its spin lock), and the buffer
 * to the thread to be given back.
 */
static void
vioinput_done(void *cookie, uint32_t len)
{
        struct vioinput_buf *b = cookie;
        struct vioinput_softc *vi = b->vb_sc;
        const struct vioinput_event *e = &b->vb_ev;

        if (len >= sizeof(*e)) {
                if (e->type == EV_SYN) {
                        if (e->code == SYN_REPORT)
                                evdev_sync(&vi->vi_ev);
                } else {
                        evdev_push(&vi->vi_ev, e->type, e->code,
                            (int32_t)e->value);
                }
        }
        __atomic_or_fetch(&vi->vi_done, (uint64_t)1 << b->vb_index,
            __ATOMIC_RELEASE);
        vsema(&vi->vi_refill);
}

static int
vioinput_give(struct vioinput_softc *vi, unsigned int i)
{
        struct vq_seg seg;

        seg.vs_buf = &vi->vi_buf[i].vb_ev;
        seg.vs_len = sizeof(vi->vi_buf[i].vb_ev);
        return vq_submit(vi->vi_vq, &seg, 0, 1, &vi->vi_buf[i]);
}

/* Buffers back to the device as the completions free them. */
static void
vioinput_thread(void *arg)
{
        struct vioinput_softc *vi = arg;

        for (;;) {
                uint64_t done;

                psema(&vi->vi_refill);
                done = __atomic_exchange_n(&vi->vi_done, 0, __ATOMIC_ACQUIRE);
                for (unsigned int i = 0; i < VIOINPUT_NBUF; i++)
                        if ((done & ((uint64_t)1 << i)) != 0)
                                (void)vioinput_give(vi, i);
        }
}

int
vioinput_attach(struct virtio_softc *sc)
{
        static const unsigned int types[] = {
                EV_KEY, EV_REL, EV_ABS, EV_MSC, EV_SW, EV_LED
        };
        struct vioinput_softc *vi;
        char name[EVDEV_NAMELEN];
        unsigned int size, bus = BUS_VIRTUAL, vendor = 0, product = 0;
        int any = 0, unit;

        if (virtio_negotiate(sc, 0) == 0) {
                printf("vioinput: feature negotiation failed\n");
                return -1;
        }
        vi = kmem_zalloc(sizeof(*vi), KM_SLEEP);
        vi->vi_virtio = sc;

        size = vi_select(sc, VIRTIO_INPUT_CFG_ID_NAME, 0);
        if (size >= sizeof(name))
                size = sizeof(name) - 1;
        for (unsigned int i = 0; i < size; i++)
                name[i] = (char)vi_byte(sc, i);
        name[size] = '\0';
        if (size == 0)
                snprintf(name, sizeof(name), "virtio input");
        if (vi_select(sc, VIRTIO_INPUT_CFG_ID_DEVIDS, 0) >= 8) {
                uint32_t w0 = vi_word(sc, 0), w1 = vi_word(sc, 4);

                bus = w0 & 0xffff;
                vendor = w0 >> 16;
                product = w1 & 0xffff;
        }
        evdev_init(&vi->vi_ev, name, (uint16_t)bus, (uint16_t)vendor,
            (uint16_t)product);
        size = vi_select(sc, VIRTIO_INPUT_CFG_PROP_BITS, 0);
        for (unsigned int byte = 0; byte < size && byte * 8 <= INPUT_PROP_MAX;
            byte++)
                for (unsigned int bit = 0; bit < 8; bit++)
                        if ((vi_byte(sc, byte) & (1u << bit)) != 0)
                                evdev_prop(&vi->vi_ev, byte * 8 + bit);
        for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++)
                any |= vi_events(vi, types[i]);
        (void)vi_select(sc, 0, 0);
        if (!any) {
                printf("vioinput: %s sends no events\n", name);
                kmem_free(vi, sizeof(*vi));
                return -1;
        }

        sema_init(&vi->vi_refill, 0, "vioinput");
        vi->vi_vq = virtio_alloc_vq(sc, 0, VIOINPUT_NBUF, vioinput_done,
            "vioinput");
        if (vi->vi_vq == NULL) {
                kmem_free(vi, sizeof(*vi));
                return -1;
        }
        sc->vs_child = vi;
        if ((unit = evdev_register(&vi->vi_ev)) < 0) {
                printf("vioinput: %s: no free /dev/input unit\n", name);
                return -1;
        }
        virtio_ready(sc);
        for (unsigned int i = 0; i < VIOINPUT_NBUF && i < vi->vi_vq->vq_size;
            i++) {
                vi->vi_buf[i].vb_sc = vi;
                vi->vi_buf[i].vb_index = i;
                if (vioinput_give(vi, i) != 0)
                        break;
        }
        if (kthread_create(vioinput_thread, vi, PRI_KERNEL + 5,
            "vioinput") == NULL) {
                printf("vioinput: no thread\n");
                return -1;
        }
        printf("vioinput: %s, /dev/input/event%d\n", name, unit);
        return 0;
}
