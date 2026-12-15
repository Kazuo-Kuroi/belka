/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-15
 * SPDX-License-Identifier: MIT
 */

/*
 * A monitor's EDID: read over GMBUS (DDC on an HDMI or DVI port's pin
 * pair) or over a DisplayPort AUX channel (I2C carried in AUX
 * messages), and decoded.
 *
 * GMBUS (Volume 12, GMBUS Controller Programming Interface; Volume 2c
 * for GMBUS0-3) runs a read with an index: a START, the address and a
 * write of the index, a RESTART, the address and a read of the bytes,
 * and a STOP. It cannot write E-DDC's segment pointer, so over GMBUS
 * only blocks 0 and 1 (segment 0) are read.
 *
 * AUX (Volume 12, AUX programming sequence; Volume 2c for DDI_AUX_CTL
 * and DDI_AUX_DATA) sends one request message and takes one reply. The
 * messages are DisplayPort's: a native read of the receiver's DPCD, or
 * I2C over AUX, whose writes and reads carry middle-of-transaction (MOT)
 * until a request without it ends the I2C transaction with a STOP. A
 * reply's first byte says whether the receiver, and then the I2C
 * device, took the request (ACK), refused it (NACK) or asks for it
 * again (DEFER). Without PSR or GTC in use, as with skld, the AUX mutex
 * is not needed.
 *
 * The EDID layout is VESA E-EDID's (version 1.3 and 1.4): the 128-byte
 * base block, its detailed timing and display descriptors, and the
 * CTA-861 extension: its video data block's codes, and its
 * vendor-specific data block with the IEEE OUI 00-0C-03, which marks an
 * HDMI sink.
 */

#define _XOPEN_SOURCE 700

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "skl.h"

/*
 * Waits spin on the status registers against the monotonic clock: a
 * sleep would last a clock tick (10 ms), longer than a whole AUX
 * transaction, and a 128-byte GMBUS read takes about 12 ms at 100 kHz.
 * Each wait is bounded, so that a GPU that never answers cannot keep
 * skld past its claim's watchdog.
 */
#define GMBUS_US        250000          /* for a whole GMBUS read */
#define AUX_US          10000           /* for one AUX message: 1.6 ms */
#define AUX_DEFER_US    500             /* between tries after a DEFER */
#define AUX_TRIES       32

/* AUX request commands, in the header's first byte's bits 7:4. */
#define AUX_I2C_WRITE   0x0
#define AUX_I2C_READ    0x1
#define AUX_I2C_MOT     0x4
#define AUX_NATIVE_READ 0x9

/* A reply's first byte: bits 5:4 the receiver's, 7:6 the I2C device's. */
#define AUX_REPLY(b)    (((b) >> 4) & 0x3)
#define AUX_I2C_REPLY(b) (((b) >> 6) & 0x3)
#define AUX_ACK         0
#define AUX_NACK        1
#define AUX_DEFER       2

#define DDC_SEGMENT     0x30            /* E-DDC's segment pointer */

uint64_t
skl_now_us(void)
{
        struct timespec ts;

        (void)clock_gettime(CLOCK_MONOTONIC, &ts);
        return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000;
}

static void
spin_us(uint64_t us)
{
        uint64_t until = skl_now_us() + us;

        while (skl_now_us() < until)
                ;
}

static uint32_t
rd(const struct skl_io *io, uint32_t off)
{
        return io->rd(io->arg, off);
}

static void
wr(const struct skl_io *io, uint32_t off, uint32_t v)
{
        io->wr(io->arg, off, v);
}

/* GMBUS stopped and reset, its pins let go, and its semaphore given back. */
static void
gmbus_end(const struct skl_io *io)
{
        wr(io, SKL_GMBUS1, SKL_GMBUS_SW_CLR_INT);
        wr(io, SKL_GMBUS1, 0);
        wr(io, SKL_GMBUS0, 0);
        wr(io, SKL_GMBUS2, SKL_GMBUS_INUSE);
}

/*
 * Till the bits of want are set (or, with clear, clear), or until: 1, or
 * 0 with *why on a NAK, a stall, or the time up (with what GMBUS says).
 */
static int
gmbus_wait(const struct skl_io *io, uint32_t want, int clear,
    uint64_t until, const char **why)
{
        static char text[96];

        for (;;) {
                uint32_t v = rd(io, SKL_GMBUS2);

                if ((v & SKL_GMBUS_NAK) != 0) {
                        *why = "no acknowledge (no device on the bus)";
                        return 0;
                }
                if ((v & SKL_GMBUS_STALL_TO) != 0) {
                        *why = "the device stalled the bus too long";
                        return 0;
                }
                if (clear ? (v & want) == 0 : (v & want) != 0)
                        return 1;
                if (skl_now_us() >= until) {
                        snprintf(text, sizeof(text), "GMBUS timed out "
                            "waiting for %s: GMBUS0 %#x GMBUS1 %#x GMBUS2 "
                            "%#x", clear ? "idle" : "data",
                            rd(io, SKL_GMBUS0), rd(io, SKL_GMBUS1), v);
                        *why = text;
                        return 0;
                }
        }
}

int
skl_gmbus_read(const struct skl_io *io, unsigned int pin, uint8_t addr,
    uint8_t index, uint8_t *buf, size_t len, const char **why)
{
        if (len == 0 || len > SKL_GMBUS_MAX) {
                *why = "a GMBUS read is 1 to 256 bytes";
                return -1;
        }
        uint64_t until = skl_now_us() + GMBUS_US;

        if ((rd(io, SKL_GMBUS2) & SKL_GMBUS_INUSE) != 0) {
                *why = "GMBUS is in use";
                return -1;
        }
        wr(io, SKL_GMBUS1, SKL_GMBUS_SW_CLR_INT);
        wr(io, SKL_GMBUS1, 0);
        wr(io, SKL_GMBUS0, SKL_GMBUS_RATE_100K | pin);
        wr(io, SKL_GMBUS1, SKL_GMBUS_SW_RDY | SKL_GMBUS_ENT |
            SKL_GMBUS_INDEX_STOP | SKL_GMBUS_COUNT(len) |
            SKL_GMBUS_INDEX(index) | SKL_GMBUS_READ(addr));
        for (size_t got = 0; got < len; got += 4) {
                uint32_t v;

                if (gmbus_wait(io, SKL_GMBUS_HW_RDY, 0, until, why) == 0) {
                        gmbus_end(io);
                        return -1;
                }
                v = rd(io, SKL_GMBUS3);
                for (size_t k = 0; k < 4 && got + k < len; k++)
                        buf[got + k] = (uint8_t)(v >> (8 * k));
        }
        if (gmbus_wait(io, SKL_GMBUS_ACTIVE, 1, until, why) == 0) {
                gmbus_end(io);
                return -1;
        }
        wr(io, SKL_GMBUS0, 0);
        wr(io, SKL_GMBUS2, SKL_GMBUS_INUSE);
        return 0;
}

int
skl_aux_xfer(const struct skl_io *io, unsigned int port, const uint8_t *req,
    size_t rlen, uint8_t *rep, size_t *replen, const char **why)
{
        uint32_t ctl;
        uint64_t until;
        size_t n;

        if (rlen == 0 || rlen > SKL_AUX_MAX) {
                *why = "an AUX message is 1 to 20 bytes";
                return -1;
        }
        for (unsigned int i = 0; i < SKL_AUX_MAX / 4; i++) {
                uint32_t v = 0;

                for (unsigned int k = 0; k < 4; k++)
                        if (4 * i + k < rlen)
                                v |= (uint32_t)req[4 * i + k] << (24 - 8 * k);
                wr(io, SKL_AUX_DATA(port, i), v);
        }
        wr(io, SKL_AUX_CTL(port), SKL_AUX_BUSY | SKL_AUX_DONE |
            SKL_AUX_TIMEOUT | SKL_AUX_RX_ERR | SKL_AUX_TIMEOUT_1600 |
            SKL_AUX_SET_SIZE(rlen) | SKL_AUX_SYNC);
        until = skl_now_us() + AUX_US;
        do
                ctl = rd(io, SKL_AUX_CTL(port));
        while ((ctl & SKL_AUX_BUSY) != 0 && skl_now_us() < until);
        if ((ctl & SKL_AUX_BUSY) != 0) {
                *why = "the AUX channel stayed busy";
                return -1;
        }
        if ((ctl & SKL_AUX_TIMEOUT) != 0) {
                *why = "no reply (no DisplayPort receiver)";
                return -1;
        }
        if ((ctl & SKL_AUX_RX_ERR) != 0 || SKL_AUX_SIZE(ctl) == 0 ||
            SKL_AUX_SIZE(ctl) > SKL_AUX_MAX) {
                *why = "a bad AUX reply";
                return -1;
        }
        n = SKL_AUX_SIZE(ctl);
        for (size_t k = 0; k < n; k++)
                rep[k] = (uint8_t)(rd(io, SKL_AUX_DATA(port, k / 4)) >>
                    (24 - 8 * (k % 4)));
        *replen = n;
        return 0;
}

/*
 * One request, again while the receiver or the I2C device defers it:
 * the reply's data bytes (after its first) in rep, and how many.
 */
static int
aux_req(const struct skl_io *io, unsigned int port, const uint8_t *req,
    size_t rlen, uint8_t *rep, size_t *n, const char **why)
{
        uint8_t r[SKL_AUX_MAX];
        size_t got;

        for (unsigned int t = 0; t < AUX_TRIES; t++) {
                if (skl_aux_xfer(io, port, req, rlen, r, &got, why) != 0)
                        return -1;
                if (AUX_REPLY(r[0]) == AUX_NACK) {
                        *why = "the DisplayPort receiver refused";
                        return -1;
                }
                if (AUX_REPLY(r[0]) == AUX_DEFER ||
                    AUX_I2C_REPLY(r[0]) == AUX_DEFER) {
                        spin_us(AUX_DEFER_US);
                        continue;
                }
                if (AUX_I2C_REPLY(r[0]) == AUX_NACK) {
                        *why = "no acknowledge on the I2C bus";
                        return -1;
                }
                *n = got - 1;
                if (rep != NULL)
                        memcpy(rep, r + 1, got - 1);
                return 0;
        }
        *why = "the receiver kept deferring";
        return -1;
}

int
skl_dpcd_read(const struct skl_io *io, unsigned int port, uint32_t addr,
    uint8_t *buf, size_t len, const char **why)
{
        while (len > 0) {
                size_t chunk = len < 16 ? len : 16, got;
                uint8_t req[4] = {
                        (uint8_t)(AUX_NATIVE_READ << 4 | (addr >> 16 & 0xf)),
                        (uint8_t)(addr >> 8), (uint8_t)addr,
                        (uint8_t)(chunk - 1)
                };

                if (aux_req(io, port, req, sizeof(req), buf, &got, why) != 0)
                        return -1;
                if (got == 0 || got > chunk) {
                        *why = "a short DPCD reply";
                        return -1;
                }
                buf += got;
                addr += (uint32_t)got;
                len -= got;
        }
        return 0;
}

/* An I2C-over-AUX write of n bytes (0: the address only) to addr. */
static int
aux_i2c_write(const struct skl_io *io, unsigned int port, uint8_t addr,
    int mot, const uint8_t *data, size_t n, const char **why)
{
        uint8_t req[SKL_AUX_MAX];
        size_t got, len = 3;

        req[0] = (uint8_t)((AUX_I2C_WRITE | (mot ? AUX_I2C_MOT : 0)) << 4);
        req[1] = 0;
        req[2] = addr;
        if (n > 0) {
                req[3] = (uint8_t)(n - 1);
                memcpy(req + 4, data, n);
                len = 4 + n;
        }
        return aux_req(io, port, req, len, NULL, &got, why);
}

int
skl_aux_edid_read(const struct skl_io *io, unsigned int port, unsigned int
    block, uint8_t *buf, const char **why)
{
        uint8_t seg = (uint8_t)(block / 2), off = (uint8_t)(block % 2 * 128);
        uint8_t stop[3] = { (uint8_t)(AUX_I2C_READ << 4), 0, SKL_EDID_ADDR };
        const char *stopwhy = "";
        size_t got, n = 0;
        int bad;

        bad = (seg != 0 &&
            aux_i2c_write(io, port, DDC_SEGMENT, 1, &seg, 1, why) != 0) ||
            aux_i2c_write(io, port, SKL_EDID_ADDR, 1, &off, 1, why) != 0;
        while (!bad && n < SKL_EDID_BLOCK) {
                uint8_t req[4] = {
                        (AUX_I2C_READ | AUX_I2C_MOT) << 4, 0, SKL_EDID_ADDR,
                        15
                };

                bad = aux_req(io, port, req, sizeof(req), buf + n, &got,
                    why) != 0;
                if (!bad && (got == 0 || got > 16 ||
                    n + got > SKL_EDID_BLOCK)) {
                        *why = "a short I2C-over-AUX reply";
                        bad = 1;
                }
                if (!bad)
                        n += got;
        }
        /* The I2C transaction ends (a STOP) whatever happened. */
        if (aux_req(io, port, stop, sizeof(stop), NULL, &got, &stopwhy) != 0 &&
            !bad) {
                *why = stopwhy;
                bad = 1;
        }
        return bad ? -1 : 0;
}

int
skl_gmbus_edid_read(const struct skl_io *io, unsigned int pin,
    unsigned int block, uint8_t *buf, const char **why)
{
        if (block > 1) {
                *why = "GMBUS cannot write the E-DDC segment pointer";
                return -1;
        }
        return skl_gmbus_read(io, pin, SKL_EDID_ADDR, (uint8_t)(block * 128),
            buf, SKL_EDID_BLOCK, why);
}

/* --- Decoding. --- */

static const uint8_t edid_header[8] = {
        0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00
};

int
skl_edid_sum_ok(const uint8_t *b)
{
        uint8_t sum = 0;

        for (unsigned int i = 0; i < SKL_EDID_BLOCK; i++)
                sum = (uint8_t)(sum + b[i]);
        return sum == 0;
}

/* A detailed timing descriptor (18 bytes, its clock not 0) as a mode. */
static void
dtd(const uint8_t *t, struct skl_mode *m)
{
        unsigned int ha = t[2] | (t[4] >> 4) << 8;
        unsigned int hb = t[3] | (t[4] & 0xf) << 8;
        unsigned int va = t[5] | (t[7] >> 4) << 8;
        unsigned int vb = t[6] | (t[7] & 0xf) << 8;
        unsigned int hso = t[8] | (t[11] >> 6 & 0x3) << 8;
        unsigned int hsw = t[9] | (t[11] >> 4 & 0x3) << 8;
        unsigned int vso = (t[10] >> 4) | (t[11] >> 2 & 0x3) << 4;
        unsigned int vsw = (t[10] & 0xf) | (t[11] & 0x3) << 4;

        memset(m, 0, sizeof(*m));
        m->sm_khz = (unsigned int)(t[0] | t[1] << 8) * 10;
        m->sm_hdisp = ha;
        m->sm_hss = ha + hso;
        m->sm_hse = ha + hso + hsw;
        m->sm_htot = ha + hb;
        m->sm_vdisp = va;
        m->sm_vss = va + vso;
        m->sm_vse = va + vso + vsw;
        m->sm_vtot = va + vb;
        m->sm_interlaced = (t[17] & 0x80) != 0;
        if ((t[17] & 0x18) == 0x18) {           /* digital, separate syncs */
                m->sm_hpos = (t[17] & 0x02) != 0;
                m->sm_vpos = (t[17] & 0x04) != 0;
        }
}

/* A display descriptor's text: up to 13 bytes, to a newline, trimmed. */
static void
text(const uint8_t *t, char *s)
{
        size_t n = 0;

        for (unsigned int i = 5; i < 18 && t[i] != '\n'; i++)
                s[n++] = t[i] >= 0x20 && t[i] < 0x7f ? (char)t[i] : '?';
        while (n > 0 && s[n - 1] == ' ')
                n--;
        s[n] = '\0';
}

static void
add_mode(struct skl_edid *e, const uint8_t *t)
{
        if (e->se_nmodes < SKL_EDID_MODES)
                dtd(t, &e->se_modes[e->se_nmodes++]);
}

/* The descriptors of the base block: modes, name, serial, range limits. */
static void
base_descriptors(struct skl_edid *e, const uint8_t *b)
{
        for (unsigned int i = 0; i < 4; i++) {
                const uint8_t *t = b + 54 + 18 * i;

                if (t[0] != 0 || t[1] != 0) {
                        add_mode(e, t);
                        continue;
                }
                switch (t[3]) {
                case 0xfc:
                        text(t, e->se_name);
                        break;
                case 0xff:
                        text(t, e->se_serialtext);
                        break;
                case 0xfd:
                        e->se_range = 1;
                        e->se_vmin = t[5];
                        e->se_vmax = t[6];
                        e->se_hmin = t[7];
                        e->se_hmax = t[8];
                        e->se_maxmhz = t[9] * 10u;
                        break;
                }
        }
}

/* A CTA-861 extension: whether HDMI, and its detailed timings. */
static void
cta(struct skl_edid *e, const uint8_t *x)
{
        unsigned int d = x[2];

        e->se_cta = 1;
        if (d < 4 || d > SKL_EDID_BLOCK - 1)
                d = 4;
        for (unsigned int i = 4; i < d; ) {
                unsigned int tag = x[i] >> 5, len = x[i] & 0x1f;

                if (i + 1 + len > d)
                        break;
                if (tag == 3 && len >= 3 && x[i + 1] == 0x03 &&
                    x[i + 2] == 0x0c && x[i + 3] == 0x00)
                        e->se_hdmi = 1;
                for (unsigned int k = 1; tag == 2 && k <= len; k++) {
                        /* 129-192: codes 1-64, marked native */
                        unsigned int b = x[i + k], vic = b >= 129 &&
                            b <= 192 ? b & 0x7f : b;

                        if (vic != 0 && e->se_nvics < SKL_EDID_VICS)
                                e->se_vics[e->se_nvics++] = vic;
                }
                i += 1 + len;
        }
        if (x[2] < 4)
                return;
        for (unsigned int i = x[2]; i + 18 <= SKL_EDID_BLOCK - 1; i += 18) {
                if (x[i] == 0 && x[i + 1] == 0)
                        break;
                add_mode(e, x + i);
        }
}

int
skl_edid_parse(const uint8_t *b, size_t len, struct skl_edid *e,
    const char **why)
{
        uint16_t mfg;

        memset(e, 0, sizeof(*e));
        if (len < SKL_EDID_BLOCK || memcmp(b, edid_header, 8) != 0) {
                *why = "no EDID header";
                return -1;
        }
        if (!skl_edid_sum_ok(b)) {
                *why = "the EDID's checksum is bad";
                return -1;
        }
        mfg = (uint16_t)(b[8] << 8 | b[9]);
        e->se_vendor[0] = (char)('A' - 1 + (mfg >> 10 & 0x1f));
        e->se_vendor[1] = (char)('A' - 1 + (mfg >> 5 & 0x1f));
        e->se_vendor[2] = (char)('A' - 1 + (mfg & 0x1f));
        e->se_product = (uint16_t)(b[10] | b[11] << 8);
        e->se_serial = (uint32_t)b[12] | (uint32_t)b[13] << 8 |
            (uint32_t)b[14] << 16 | (uint32_t)b[15] << 24;
        e->se_week = b[16];
        e->se_year = 1990u + b[17];
        e->se_version = b[18];
        e->se_revision = b[19];
        e->se_digital = (b[20] & 0x80) != 0;
        e->se_hcm = b[21];
        e->se_vcm = b[22];
        e->se_nexts = b[126];
        base_descriptors(e, b);
        e->se_nbase = e->se_nmodes;
        for (unsigned int k = 1; k <= e->se_nexts &&
            (size_t)(k + 1) * SKL_EDID_BLOCK <= len; k++) {
                const uint8_t *x = b + k * SKL_EDID_BLOCK;

                if (!skl_edid_sum_ok(x)) {
                        e->se_badext++;
                        continue;
                }
                e->se_nread++;
                if (x[0] == 0x02)
                        cta(e, x);
        }
        return 0;
}

/* A mode's refresh rate in millihertz. */
unsigned int
skl_mode_mhz(const struct skl_mode *m)
{
        uint64_t f = (uint64_t)m->sm_khz * 1000000u;
        uint64_t px = (uint64_t)m->sm_htot * m->sm_vtot;

        if (px == 0)
                return 0;
        if (m->sm_interlaced)
                f *= 2;
        return (unsigned int)((f + px / 2) / px);
}

void
skl_mode_print(FILE *f, const struct skl_mode *m)
{
        unsigned int hz = skl_mode_mhz(m);

        fprintf(f, "%ux%u%s at %u.%03u Hz, clock %u.%03u MHz; h %u %u %u %u "
            "%chsync, v %u %u %u %u %cvsync\n", m->sm_hdisp, m->sm_vdisp,
            m->sm_interlaced ? "i" : "", hz / 1000, hz % 1000,
            m->sm_khz / 1000, m->sm_khz % 1000, m->sm_hdisp, m->sm_hss,
            m->sm_hse, m->sm_htot, m->sm_hpos ? '+' : '-', m->sm_vdisp,
            m->sm_vss, m->sm_vse, m->sm_vtot, m->sm_vpos ? '+' : '-');
}

void
skl_edid_print(FILE *f, const struct skl_edid *e)
{
        fprintf(f, "    %s, product %#06x, serial %u", e->se_vendor,
            e->se_product, e->se_serial);
        if (e->se_name[0] != '\0')
                fprintf(f, ", \"%s\"", e->se_name);
        if (e->se_serialtext[0] != '\0')
                fprintf(f, ", serial \"%s\"", e->se_serialtext);
        fprintf(f, "\n    EDID %u.%u, %s input", e->se_version,
            e->se_revision, e->se_digital ? "digital" : "analog");
        if (e->se_week >= 1 && e->se_week <= 54)
                fprintf(f, ", made week %u of %u", e->se_week, e->se_year);
        else
                fprintf(f, ", made %u", e->se_year);
        if (e->se_hcm != 0 && e->se_vcm != 0)
                fprintf(f, ", %ux%u cm", e->se_hcm, e->se_vcm);
        fprintf(f, "\n    %u extension(s)", e->se_nexts);
        if (e->se_nread < e->se_nexts)
                fprintf(f, " (%u read)", e->se_nread);
        if (e->se_badext != 0)
                fprintf(f, ", %u with a bad checksum", e->se_badext);
        if (e->se_cta)
                fprintf(f, "; CTA-861%s", e->se_hdmi ? ", HDMI" : "");
        for (unsigned int i = 0; i < e->se_nvics; i++)
                fprintf(f, "%s%u", i == 0 ? "; video codes " : " ",
                    e->se_vics[i]);
        fprintf(f, "\n");
        if (e->se_range)
                fprintf(f, "    range: %u-%u Hz, %u-%u kHz, clock to %u MHz\n",
                    e->se_vmin, e->se_vmax, e->se_hmin, e->se_hmax,
                    e->se_maxmhz);
        for (unsigned int i = 0; i < e->se_nmodes; i++) {
                fprintf(f, "    %s ", i == 0 && e->se_nbase > 0 ?
                    "preferred:" : "mode:     ");
                skl_mode_print(f, &e->se_modes[i]);
        }
}
