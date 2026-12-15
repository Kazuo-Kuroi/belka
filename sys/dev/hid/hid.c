/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-15
 * SPDX-License-Identifier: MIT
 */

/*
 * HID report descriptors (HID 1.11, 6.2.2): hid.h.
 *
 * A descriptor is a run of items. A short item's first byte is its
 * tag (bits 7-4), its type (3-2: main, global, local) and its data's
 * size (1-0: 0, 1, 2 or 4 bytes, little-endian); a long item (0xfe) is
 * skipped. Global items (the usage page, logical extent, report size,
 * count and ID) hold until changed, and Push and Pop save and restore
 * them; local items (usages, a usage range) hold for the next main item
 * only. Each main item places its values in its report: the report of
 * the current ID, its kind's bits so far. A constant item is padding.
 *
 * A usage of 1 or 2 bytes is on the usage page current when it is
 * given; one of 4 bytes carries its page in the high 16 bits. A logical
 * extent whose minimum is not negative is unsigned: a maximum that read
 * signed would be negative (0xff in one byte) is taken unsigned.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/input.h>
#include <sys/kmem.h>
#include <sys/systm.h>

#include "dev/hid/hid.h"

#define MAXLOCAL        64              /* usages before a main item */
#define MAXSTACK        4               /* Push depth */
#define MAXDEPTH        16              /* collections */

/* Item tags, by type. */
#define MAIN_INPUT      0x8
#define MAIN_OUTPUT     0x9
#define MAIN_COLL       0xa
#define MAIN_FEATURE    0xb
#define MAIN_ENDCOLL    0xc
#define GLOB_PAGE       0x0
#define GLOB_LMIN       0x1
#define GLOB_LMAX       0x2
#define GLOB_SIZE       0x7
#define GLOB_ID         0x8
#define GLOB_COUNT      0x9
#define GLOB_PUSH       0xa
#define GLOB_POP        0xb
#define LOC_USAGE       0x0
#define LOC_UMIN        0x1
#define LOC_UMAX        0x2
#define COLL_APPLICATION 1

struct globals {
        uint32_t        page;
        int32_t         lmin, lmax;
        uint32_t        lmax_u;         /* as unsigned */
        int             lmax_neg;       /* it read negative */
        uint32_t        size, count;
        uint32_t        id;
};

struct state {
        struct globals  g, stack[MAXSTACK];
        unsigned int    sp;
        uint32_t        usage[MAXLOCAL];
        unsigned int    nusage;
        uint32_t        umin, umax;
        int             hasmin, hasmax;
        uint32_t        coll[MAXDEPTH], app[MAXDEPTH];
        unsigned int    depth, collno;
        uint16_t        collnos[MAXDEPTH];
        uint32_t        pos[3][256];    /* bits so far, by kind and ID */
};

static uint32_t
with_page(const struct state *st, uint32_t v, unsigned int size)
{
        return size == 4 ? v : st->g.page << 16 | (v & 0xffff);
}

/* The extent, made unsigned if its minimum is not negative. */
static void
extent(const struct globals *g, int32_t *lmin, int32_t *lmax)
{
        *lmin = g->lmin;
        *lmax = g->lmax;
        if (g->lmin >= 0 && g->lmax_neg)
                *lmax = g->lmax_u > INT32_MAX ? INT32_MAX :
                    (int32_t)g->lmax_u;
}

static int
add_field(struct hid_desc *d, const struct state *st, unsigned int kind,
    unsigned int flags, uint32_t pos, uint32_t count, uint32_t usage)
{
        struct hid_field *f;

        if (d->d_n >= HID_MAXFIELDS)
                return -1;
        f = &d->d_f[d->d_n++];
        memset(f, 0, sizeof(*f));
        f->f_kind = (uint8_t)kind;
        f->f_report = (uint8_t)st->g.id;
        f->f_flags = (uint8_t)flags;
        f->f_size = (uint8_t)st->g.size;
        f->f_count = (uint16_t)count;
        f->f_page = (uint16_t)(usage >> 16);
        f->f_usage = (uint16_t)usage;
        f->f_pos = pos;
        extent(&st->g, &f->f_lmin, &f->f_lmax);
        f->f_app = st->depth > 0 ? st->app[st->depth - 1] : 0;
        f->f_phys = st->depth > 0 ? st->coll[st->depth - 1] : 0;
        f->f_collno = st->depth > 0 ? st->collnos[st->depth - 1] : 0;
        return 0;
}

/* A main item's values placed in its report. */
static int
main_item(struct hid_desc *d, struct state *st, unsigned int kind,
    unsigned int flags)
{
        uint32_t *pos = &st->pos[kind][st->g.id & 0xff];
        uint32_t size = st->g.size, count = st->g.count, at = *pos;
        struct hid_field *f;

        if (size == 0 || size > 32 || count == 0 || count > 1024)
                return size > 32 ? -1 : 0;
        *pos += size * count;
        if ((flags & HID_CONSTANT) != 0)
                return 0;                       /* padding */
        if ((flags & HID_VARIABLE) != 0) {
                for (uint32_t i = 0; i < count; i++) {
                        uint32_t u;

                        if (i < st->nusage)
                                u = st->usage[i];
                        else if (st->hasmin && st->umin + i <= st->umax)
                                u = st->umin + i;
                        else if (st->nusage > 0)
                                u = st->usage[st->nusage - 1];
                        else
                                u = st->hasmax ? st->umax : 0;
                        if (add_field(d, st, kind, flags, at + i * size, 1,
                            u) != 0)
                                return -1;
                }
                return 0;
        }
        /* An array: its slots, and the usages its values stand for. */
        if (add_field(d, st, kind, flags, at, count, 0) != 0)
                return -1;
        f = &d->d_f[d->d_n - 1];
        f->f_ufirst = (uint16_t)d->d_nusages;
        if (st->hasmin && st->hasmax && st->nusage == 0) {
                if (d->d_nusages + 2 > HID_MAXUSAGES)
                        return -1;
                d->d_usages[d->d_nusages++] = st->umin;
                d->d_usages[d->d_nusages++] = st->umax;
                f->f_arange = 1;
                f->f_nusages = 2;
                return 0;
        }
        if (d->d_nusages + st->nusage > HID_MAXUSAGES)
                return -1;
        for (unsigned int i = 0; i < st->nusage; i++)
                d->d_usages[d->d_nusages++] = st->usage[i];
        f->f_nusages = (uint16_t)st->nusage;
        return 0;
}

static void
clear_locals(struct state *st)
{
        st->nusage = 0;
        st->hasmin = st->hasmax = 0;
        st->umin = st->umax = 0;
}

int
hid_parse(struct hid_desc *d, const uint8_t *p, size_t len)
{
        struct state *st = kmem_zalloc(sizeof(*st), KM_SLEEP);
        size_t i = 0;
        int error = 0;

        memset(d, 0, sizeof(*d));
        while (i < len && error == 0) {
                uint8_t b = p[i++];
                unsigned int size = b & 3, type = b >> 2 & 3, tag = b >> 4;
                uint32_t u = 0;
                int32_t s;

                if (b == 0xfe) {                /* a long item */
                        if (i + 2 > len)
                                break;
                        i += 2 + (size_t)p[i];
                        continue;
                }
                if (size == 3)
                        size = 4;
                if (i + size > len) {
                        error = -1;
                        break;
                }
                for (unsigned int k = 0; k < size; k++)
                        u |= (uint32_t)p[i + k] << (8 * k);
                i += size;
                s = size == 1 ? (int8_t)u : size == 2 ? (int16_t)u :
                    (int32_t)u;

                if (type == 0) {                /* main */
                        switch (tag) {
                        case MAIN_INPUT:
                                error = main_item(d, st, HID_INPUT, u);
                                break;
                        case MAIN_OUTPUT:
                                error = main_item(d, st, HID_OUTPUT, u);
                                break;
                        case MAIN_FEATURE:
                                error = main_item(d, st, HID_FEATURE, u);
                                break;
                        case MAIN_COLL:
                                if (st->depth >= MAXDEPTH) {
                                        error = -1;
                                        break;
                                }
                                st->coll[st->depth] = st->nusage > 0 ?
                                    st->usage[0] : 0;
                                st->app[st->depth] = (u & 0xff) ==
                                    COLL_APPLICATION || st->depth == 0 ?
                                    st->coll[st->depth] : st->app[st->depth -
                                    1];
                                st->collnos[st->depth] =
                                    (uint16_t)++st->collno;
                                st->depth++;
                                break;
                        case MAIN_ENDCOLL:
                                if (st->depth == 0)
                                        error = -1;
                                else
                                        st->depth--;
                                break;
                        }
                        clear_locals(st);
                } else if (type == 1) {         /* global */
                        switch (tag) {
                        case GLOB_PAGE:
                                st->g.page = u & 0xffff;
                                break;
                        case GLOB_LMIN:
                                st->g.lmin = s;
                                break;
                        case GLOB_LMAX:
                                st->g.lmax = s;
                                st->g.lmax_u = u;
                                st->g.lmax_neg = s < 0;
                                break;
                        case GLOB_SIZE:
                                st->g.size = u;
                                break;
                        case GLOB_ID:
                                if (u == 0 || u > 255) {
                                        error = -1;
                                        break;
                                }
                                st->g.id = u;
                                d->d_ids = 1;
                                break;
                        case GLOB_COUNT:
                                st->g.count = u;
                                break;
                        case GLOB_PUSH:
                                if (st->sp >= MAXSTACK)
                                        error = -1;
                                else
                                        st->stack[st->sp++] = st->g;
                                break;
                        case GLOB_POP:
                                if (st->sp == 0)
                                        error = -1;
                                else
                                        st->g = st->stack[--st->sp];
                                break;
                        }
                } else if (type == 2) {         /* local */
                        switch (tag) {
                        case LOC_USAGE:
                                if (st->nusage < MAXLOCAL)
                                        st->usage[st->nusage++] =
                                            with_page(st, u, size);
                                break;
                        case LOC_UMIN:
                                st->umin = with_page(st, u, size);
                                st->hasmin = 1;
                                break;
                        case LOC_UMAX:
                                st->umax = with_page(st, u, size);
                                st->hasmax = 1;
                                break;
                        }
                }
        }
        if (error == 0 && st->depth != 0)
                error = -1;                     /* a collection left open */
        for (unsigned int id = 0; id < 256; id++)
                if (st->pos[HID_INPUT][id] != 0)
                        d->d_inlen[id] = (uint16_t)((st->pos[HID_INPUT][id] +
                            7) / 8 + (d->d_ids ? 1 : 0));
        kmem_free(st, sizeof(*st));
        return error;
}

int32_t
hid_get(const struct hid_desc *d, const struct hid_field *f,
    const uint8_t *r, size_t len, unsigned int i)
{
        size_t off = d->d_ids ? 1 : 0;
        uint32_t bit = f->f_pos + i * f->f_size, v = 0;

        if (f->f_size == 0 || len < off ||
            (bit + f->f_size + 7) / 8 > len - off)
                return 0;
        r += off;
        for (unsigned int k = 0; k < f->f_size; k++, bit++)
                v |= (uint32_t)(r[bit / 8] >> (bit % 8) & 1) << k;
        if (f->f_lmin < 0 && f->f_size < 32 && (v >> (f->f_size - 1)) != 0)
                v |= ~0u << f->f_size;          /* sign-extended */
        return (int32_t)v;
}

uint32_t
hid_array_usage(const struct hid_desc *d, const struct hid_field *f,
    int32_t v)
{
        int64_t i = (int64_t)v - f->f_lmin;

        if (i < 0 || v < f->f_lmin || v > f->f_lmax)
                return 0;
        if (f->f_arange) {
                uint32_t first = d->d_usages[f->f_ufirst];
                uint32_t last = d->d_usages[f->f_ufirst + 1];

                return first + (uint64_t)i <= last ?
                    first + (uint32_t)i : 0;
        }
        return i < f->f_nusages ? d->d_usages[f->f_ufirst + i] : 0;
}

/*
 * Keyboard usages (HID Usage Tables, page 7) as evdev keys. The
 * modifiers' usages, 0xe0 to 0xe7, are a boot report's first byte's
 * bits 0 to 7.
 */
const uint16_t hid_kbd_evkey[256] = {
        [0x04] = KEY_A, [0x05] = KEY_B, [0x06] = KEY_C, [0x07] = KEY_D,
        [0x08] = KEY_E, [0x09] = KEY_F, [0x0a] = KEY_G, [0x0b] = KEY_H,
        [0x0c] = KEY_I, [0x0d] = KEY_J, [0x0e] = KEY_K, [0x0f] = KEY_L,
        [0x10] = KEY_M, [0x11] = KEY_N, [0x12] = KEY_O, [0x13] = KEY_P,
        [0x14] = KEY_Q, [0x15] = KEY_R, [0x16] = KEY_S, [0x17] = KEY_T,
        [0x18] = KEY_U, [0x19] = KEY_V, [0x1a] = KEY_W, [0x1b] = KEY_X,
        [0x1c] = KEY_Y, [0x1d] = KEY_Z,
        [0x1e] = KEY_1, [0x1f] = KEY_2, [0x20] = KEY_3, [0x21] = KEY_4,
        [0x22] = KEY_5, [0x23] = KEY_6, [0x24] = KEY_7, [0x25] = KEY_8,
        [0x26] = KEY_9, [0x27] = KEY_0,
        [0x28] = KEY_ENTER, [0x29] = KEY_ESC, [0x2a] = KEY_BACKSPACE,
        [0x2b] = KEY_TAB, [0x2c] = KEY_SPACE, [0x2d] = KEY_MINUS,
        [0x2e] = KEY_EQUAL, [0x2f] = KEY_LEFTBRACE, [0x30] = KEY_RIGHTBRACE,
        [0x31] = KEY_BACKSLASH, [0x32] = KEY_BACKSLASH,
        [0x33] = KEY_SEMICOLON, [0x34] = KEY_APOSTROPHE, [0x35] = KEY_GRAVE,
        [0x36] = KEY_COMMA, [0x37] = KEY_DOT, [0x38] = KEY_SLASH,
        [0x39] = KEY_CAPSLOCK,
        [0x3a] = KEY_F1, [0x3b] = KEY_F2, [0x3c] = KEY_F3, [0x3d] = KEY_F4,
        [0x3e] = KEY_F5, [0x3f] = KEY_F6, [0x40] = KEY_F7, [0x41] = KEY_F8,
        [0x42] = KEY_F9, [0x43] = KEY_F10, [0x44] = KEY_F11, [0x45] = KEY_F12,
        [0x46] = KEY_SYSRQ, [0x47] = KEY_SCROLLLOCK, [0x48] = KEY_PAUSE,
        [0x49] = KEY_INSERT, [0x4a] = KEY_HOME, [0x4b] = KEY_PAGEUP,
        [0x4c] = KEY_DELETE, [0x4d] = KEY_END, [0x4e] = KEY_PAGEDOWN,
        [0x4f] = KEY_RIGHT, [0x50] = KEY_LEFT, [0x51] = KEY_DOWN,
        [0x52] = KEY_UP, [0x53] = KEY_NUMLOCK,
        [0x54] = KEY_KPSLASH, [0x55] = KEY_KPASTERISK, [0x56] = KEY_KPMINUS,
        [0x57] = KEY_KPPLUS, [0x58] = KEY_KPENTER, [0x59] = KEY_KP1,
        [0x5a] = KEY_KP2, [0x5b] = KEY_KP3, [0x5c] = KEY_KP4,
        [0x5d] = KEY_KP5, [0x5e] = KEY_KP6, [0x5f] = KEY_KP7,
        [0x60] = KEY_KP8, [0x61] = KEY_KP9, [0x62] = KEY_KP0,
        [0x63] = KEY_KPDOT, [0x64] = KEY_102ND, [0x65] = KEY_COMPOSE,
        [0x66] = KEY_POWER, [0x67] = KEY_KPEQUAL,
        [0x68] = KEY_F13, [0x69] = KEY_F14, [0x6a] = KEY_F15,
        [0x6b] = KEY_F16, [0x6c] = KEY_F17, [0x6d] = KEY_F18,
        [0x6e] = KEY_F19, [0x6f] = KEY_F20, [0x70] = KEY_F21,
        [0x71] = KEY_F22, [0x72] = KEY_F23, [0x73] = KEY_F24,
        [0x7f] = KEY_MUTE, [0x80] = KEY_VOLUMEUP, [0x81] = KEY_VOLUMEDOWN,
        [0x85] = KEY_KPCOMMA, [0x87] = KEY_RO, [0x88] = KEY_KATAKANAHIRAGANA,
        [0x89] = KEY_YEN, [0x8a] = KEY_HENKAN, [0x8b] = KEY_MUHENKAN,
        [0x8c] = KEY_KPJPCOMMA, [0x90] = KEY_HANGEUL, [0x91] = KEY_HANJA,
        [0xe0] = KEY_LEFTCTRL, [0xe1] = KEY_LEFTSHIFT, [0xe2] = KEY_LEFTALT,
        [0xe3] = KEY_LEFTMETA, [0xe4] = KEY_RIGHTCTRL,
        [0xe5] = KEY_RIGHTSHIFT, [0xe6] = KEY_RIGHTALT,
        [0xe7] = KEY_RIGHTMETA,
};

/* --- The self-test: the parser's corners. --- */

int
hid_selftest(void)
{
        /*
         * Push and Pop, a 4-byte (extended) usage, an unsigned maximum
         * of 0xff in one byte, a long item, and a signed field.
         */
        static const uint8_t ok[] = {
                0x05, 0x01, 0x09, 0x02, 0xa1, 0x01,
                0xa4,                           /* Push */
                0x15, 0x00, 0x25, 0xff,         /* 0 to 255, unsigned */
                0x75, 0x08, 0x95, 0x01,
                0x0b, 0x30, 0x00, 0x01, 0x00,   /* Desktop X, extended */
                0x81, 0x02,
                0xb4,                           /* Pop: extent gone */
                0xfe, 0x02, 0x00, 0xaa, 0xbb,   /* a long item, skipped */
                0x15, 0xf0, 0x25, 0x0f, 0x75, 0x05, 0x95, 0x01,
                0x09, 0x31, 0x81, 0x02,         /* Y, -16 to 15, 5 bits */
                0xc0,
        };
        static const uint8_t open[] = { 0x05, 0x01, 0x09, 0x02, 0xa1, 0x01 };
        static const uint8_t cut[] = { 0x05, 0x01, 0x26, 0xff };
        static const uint8_t r[] = { 0xc8, 0x1d };      /* 200; -3 */
        struct hid_desc *d = kmem_zalloc(sizeof(*d), KM_SLEEP);
        int bad = 0;

#define HT(c, msg) do {                                                 \
                if (!(c)) {                                             \
                        printf("selftest: hid: %s\n", (msg));           \
                        bad++;                                          \
                }                                                       \
        } while (0)
        HT(hid_parse(d, ok, sizeof(ok)) == 0 && d->d_n == 2 &&
            !d->d_ids && d->d_inlen[0] == 2, "two fields, 13 bits: 2 bytes");
        HT(d->d_f[0].f_page == HUP_DESKTOP && d->d_f[0].f_usage == HUD_X &&
            d->d_f[0].f_lmin == 0 && d->d_f[0].f_lmax == 255 &&
            d->d_f[0].f_app == (HUP_DESKTOP << 16 | HUD_MOUSE),
            "an extended usage; 0xff unsigned; the application");
        HT(d->d_f[1].f_usage == HUD_Y && d->d_f[1].f_pos == 8 &&
            d->d_f[1].f_size == 5 && d->d_f[1].f_lmin == -16,
            "after the long item, at bit 8, signed");
        HT(hid_get(d, &d->d_f[0], r, sizeof(r), 0) == 200 &&
            hid_get(d, &d->d_f[1], r, sizeof(r), 0) == -3,
            "200, and -3 sign-extended from 5 bits");
        HT(hid_get(d, &d->d_f[1], r, 1, 0) == 0, "a short report reads 0");
        HT(hid_parse(d, open, sizeof(open)) != 0,
            "a collection left open is refused");
        HT(hid_parse(d, cut, sizeof(cut)) != 0,
            "an item cut short is refused");
#undef HT
        kmem_free(d, sizeof(*d));
        return bad;
}
