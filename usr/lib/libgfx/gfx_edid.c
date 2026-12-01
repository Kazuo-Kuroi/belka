/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * libgfx: a display's EDID base block (VESA's Extended Display
 * Identification Data, version 1): its identity, its preferred mode
 * (the first detailed timing), and every mode it lists, detailed,
 * established and standard (the last two looked up among the DMT
 * modes). Extension blocks are not read.
 */

#include <errno.h>
#include <string.h>

#include "gfx.h"

static const uint8_t edid_header[8] = {
        0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00
};

/* The established timings, bit by bit from byte 35 (bit 7 first). */
static const struct {
        uint16_t        w, h, hz;
} established[17] = {
        { 720, 400, 70 }, { 720, 400, 88 }, { 640, 480, 60 },
        { 640, 480, 67 }, { 640, 480, 72 }, { 640, 480, 75 },
        { 800, 600, 56 }, { 800, 600, 60 },
        { 800, 600, 72 }, { 800, 600, 75 }, { 832, 624, 75 },
        { 1024, 768, 87 }, { 1024, 768, 60 }, { 1024, 768, 70 },
        { 1024, 768, 75 }, { 1280, 1024, 75 },
        { 1152, 870, 75 },
};

static void
add_mode(struct gfx_edid *e, const struct gfx_mode *m)
{
        for (unsigned int i = 0; i < e->ge_nmodes; i++)
                if (memcmp(&e->ge_modes[i], m, sizeof(*m)) == 0)
                        return;
        if (e->ge_nmodes < GFX_EDID_MAXMODES)
                e->ge_modes[e->ge_nmodes++] = *m;
}

/* A detailed timing descriptor (18 bytes, its clock not 0). */
static void
detailed(const uint8_t *d, struct gfx_mode *m)
{
        unsigned int hactive = d[2] | (d[4] & 0xf0) << 4;
        unsigned int hblank = d[3] | (d[4] & 0x0f) << 8;
        unsigned int vactive = d[5] | (d[7] & 0xf0) << 4;
        unsigned int vblank = d[6] | (d[7] & 0x0f) << 8;
        unsigned int hoff = d[8] | (d[11] & 0xc0) << 2;
        unsigned int hwidth = d[9] | (d[11] & 0x30) << 4;
        unsigned int voff = (d[10] >> 4) | (d[11] & 0x0c) << 2;
        unsigned int vwidth = (d[10] & 0x0f) | (d[11] & 0x03) << 4;

        memset(m, 0, sizeof(*m));
        m->gm_clock = (uint32_t)(d[0] | d[1] << 8) * 10;
        m->gm_hdisplay = (uint16_t)hactive;
        m->gm_hsync_start = (uint16_t)(hactive + hoff);
        m->gm_hsync_end = (uint16_t)(hactive + hoff + hwidth);
        m->gm_htotal = (uint16_t)(hactive + hblank);
        m->gm_vdisplay = (uint16_t)vactive;
        m->gm_vsync_start = (uint16_t)(vactive + voff);
        m->gm_vsync_end = (uint16_t)(vactive + voff + vwidth);
        m->gm_vtotal = (uint16_t)(vactive + vblank);
        if ((d[17] & 0x80) != 0)
                m->gm_flags |= GFX_MODE_INTERLACE;
        /* Digital separate sync: its polarities. */
        if ((d[17] & 0x18) == 0x18) {
                if ((d[17] & 0x04) != 0)
                        m->gm_flags |= GFX_MODE_PVSYNC;
                if ((d[17] & 0x02) != 0)
                        m->gm_flags |= GFX_MODE_PHSYNC;
        }
}

int
gfx_edid_parse(const uint8_t *b, size_t len, struct gfx_edid *e)
{
        unsigned int sum = 0;
        uint16_t id;

        if (len < GFX_EDID_LEN || memcmp(b, edid_header, 8) != 0) {
                errno = EINVAL;
                return -1;
        }
        for (int i = 0; i < GFX_EDID_LEN; i++)
                sum += b[i];
        if ((sum & 0xff) != 0) {
                errno = EINVAL;
                return -1;
        }
        memset(e, 0, sizeof(*e));
        id = (uint16_t)(b[8] << 8 | b[9]);
        e->ge_vendor[0] = (char)('A' - 1 + ((id >> 10) & 0x1f));
        e->ge_vendor[1] = (char)('A' - 1 + ((id >> 5) & 0x1f));
        e->ge_vendor[2] = (char)('A' - 1 + (id & 0x1f));
        e->ge_product = (uint16_t)(b[10] | b[11] << 8);
        e->ge_serial = (uint32_t)b[12] | (uint32_t)b[13] << 8 |
            (uint32_t)b[14] << 16 | (uint32_t)b[15] << 24;
        e->ge_version = b[18];
        e->ge_revision = b[19];
        e->ge_width_cm = b[21];
        e->ge_height_cm = b[22];

        /* The descriptors: detailed timings, and the monitor's name. */
        for (int i = 0; i < 4; i++) {
                const uint8_t *d = b + 54 + 18 * i;

                if (d[0] != 0 || d[1] != 0) {
                        struct gfx_mode m;

                        detailed(d, &m);
                        if (!e->ge_has_preferred) {
                                e->ge_preferred = m;
                                e->ge_has_preferred = 1;
                        }
                        add_mode(e, &m);
                } else if (d[2] == 0 && d[3] == 0xfc) {
                        int n;

                        for (n = 0; n < 13 && d[5 + n] != 0x0a; n++)
                                e->ge_name[n] = (char)d[5 + n];
                        while (n > 0 && e->ge_name[n - 1] == ' ')
                                n--;
                        e->ge_name[n] = '\0';
                }
        }

        /* The established timings, those that are standard modes. */
        for (int i = 0; i < 17; i++) {
                const struct gfx_mode *m;

                if ((b[35 + i / 8] & (0x80 >> (i % 8))) == 0)
                        continue;
                if ((m = gfx_dmt_find(established[i].w, established[i].h,
                    established[i].hz)) != NULL)
                        add_mode(e, m);
        }

        /* The standard timings: width, aspect and refresh. */
        for (int i = 0; i < 8; i++) {
                const uint8_t *s = b + 38 + 2 * i;
                const struct gfx_mode *m;
                unsigned int w, h, hz;

                if (s[0] == 0x01 && s[1] == 0x01)
                        continue;               /* unused */
                if (s[0] == 0x00)
                        continue;
                w = ((unsigned int)s[0] + 31) * 8;
                hz = (unsigned int)(s[1] & 0x3f) + 60;
                switch (s[1] >> 6) {
                case 0:                 /* 16:10 (1:1 before 1.3) */
                        h = e->ge_version == 1 && e->ge_revision < 3 ?
                            w : w * 10 / 16;
                        break;
                case 1:
                        h = w * 3 / 4;
                        break;
                case 2:
                        h = w * 4 / 5;
                        break;
                default:
                        h = w * 9 / 16;
                        break;
                }
                if ((m = gfx_dmt_find(w, h, hz)) != NULL)
                        add_mode(e, m);
        }
        return 0;
}
