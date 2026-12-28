/* SPDX-License-Identifier: MIT */
#include "uk_dl_validate.h"

#include "../common/uk_dl_format.h"
#include "../common/uk_text.h"

_Static_assert(LK_FONT_PX_MAX == UK_FONT_PX_MAX, "font size limits differ");
#include "../common/uk_utf8.h"

uk_dl_limits uk_dl_default_limits(void)
{
    uk_dl_limits l = { 65536u, 4u * 1024u * 1024u, 0, 0, 0, NULL, 0, 0 };
    return l;
}

static bool coord_ok(int32_t v)
{
    return v >= -LK_COORD_MAX && v <= LK_COORD_MAX;
}

static bool color_ok(uint32_t c) { return (c & 0xFF000000u) == 0; }

/* Check one command's payload. p points at the command header, size is
 * the declared command size (already bounds-checked against the buffer). */
static uk_dl_status check_cmd(const uk_dl_limits *lim, uint16_t version,
                              const uint8_t *p,
                              uint16_t op, uint32_t size,
                              uk_dl_handle_fn has_bitmap, void *ud)
{
    const uint8_t *a = p + UK_DL_CMD_HEADER;

    switch ((uk_dl_op)op) {
    case UK_OP_CLEAR:
        if (size != 8)
            return UK_DL_E_CMD_SIZE;
        return color_ok(uk_rd_u32(a)) ? UK_DL_OK : UK_DL_E_COLOR;

    case UK_OP_PIXEL:
        if (size != 16)
            return UK_DL_E_CMD_SIZE;
        if (!coord_ok(uk_rd_i32(a)) || !coord_ok(uk_rd_i32(a + 4)))
            return UK_DL_E_COORD;
        return color_ok(uk_rd_u32(a + 8)) ? UK_DL_OK : UK_DL_E_COLOR;

    case UK_OP_LINE:
        if (size != 24)
            return UK_DL_E_CMD_SIZE;
        for (int i = 0; i < 4; i++)
            if (!coord_ok(uk_rd_i32(a + 4 * i)))
                return UK_DL_E_COORD;
        return color_ok(uk_rd_u32(a + 16)) ? UK_DL_OK : UK_DL_E_COLOR;

    case UK_OP_RECT:
    case UK_OP_FILL_RECT:
    case UK_OP_ELLIPSE:
    case UK_OP_FILL_ELLIPSE: {
        if (size != 24)
            return UK_DL_E_CMD_SIZE;
        int32_t w = uk_rd_i32(a + 8), h = uk_rd_i32(a + 12);
        int32_t dmax = (op == UK_OP_ELLIPSE || op == UK_OP_FILL_ELLIPSE)
                           ? LK_ELLIPSE_MAX : LK_SIZE_MAX;
        if (!coord_ok(uk_rd_i32(a)) || !coord_ok(uk_rd_i32(a + 4)))
            return UK_DL_E_COORD;
        if (w < 0 || h < 0 || w > dmax || h > dmax)
            return UK_DL_E_DIMENSION;
        return color_ok(uk_rd_u32(a + 16)) ? UK_DL_OK : UK_DL_E_COLOR;
    }

    case UK_OP_POLYGON:
    case UK_OP_FILL_POLYGON: {
        if (size < 12)
            return UK_DL_E_CMD_SIZE;
        uint32_t n = uk_rd_u32(a + 4);
        uint32_t nmin = (op == UK_OP_FILL_POLYGON) ? 3u : 2u;
        if (n < nmin || n > LK_POLY_MAX)
            return UK_DL_E_POINT_COUNT;
        if (size != 12u + 8u * n)
            return UK_DL_E_CMD_SIZE;
        if (!color_ok(uk_rd_u32(a)))
            return UK_DL_E_COLOR;
        for (uint32_t i = 0; i < 2u * n; i++)
            if (!coord_ok(uk_rd_i32(a + 8 + 4 * i)))
                return UK_DL_E_COORD;
        return UK_DL_OK;
    }

    case UK_OP_BITMAP:
        if (size != 16)
            return UK_DL_E_CMD_SIZE;
        if (!coord_ok(uk_rd_i32(a + 4)) || !coord_ok(uk_rd_i32(a + 8)))
            return UK_DL_E_COORD;
        {
            int32_t bw, bh;
            if (!has_bitmap || !has_bitmap(ud, uk_rd_u32(a), &bw, &bh))
                return UK_DL_E_HANDLE;
        }
        return UK_DL_OK;

    case UK_OP_CLIP: {
        if (size != 20)
            return UK_DL_E_CMD_SIZE;
        int32_t w = uk_rd_i32(a + 8), h = uk_rd_i32(a + 12);
        if (!coord_ok(uk_rd_i32(a)) || !coord_ok(uk_rd_i32(a + 4)))
            return UK_DL_E_COORD;
        if (w < 0 || h < 0 || w > LK_SIZE_MAX || h > LK_SIZE_MAX)
            return UK_DL_E_DIMENSION;
        return UK_DL_OK;
    }

    case UK_OP_FILL_RECT_VGRADIENT: {
        if (size != 28)
            return UK_DL_E_CMD_SIZE;
        int32_t w = uk_rd_i32(a + 8), h = uk_rd_i32(a + 12);
        if (!coord_ok(uk_rd_i32(a)) || !coord_ok(uk_rd_i32(a + 4)))
            return UK_DL_E_COORD;
        if (w < 0 || h < 0 || w > LK_SIZE_MAX || h > LK_SIZE_MAX)
            return UK_DL_E_DIMENSION;
        if (!color_ok(uk_rd_u32(a + 16)) || !color_ok(uk_rd_u32(a + 20)))
            return UK_DL_E_COLOR;
        return UK_DL_OK;
    }

    case UK_OP_FONT:
        if (size != 8)
            return UK_DL_E_CMD_SIZE;
        return uk_rd_u32(a) < (version >= 5 ? UK_DL_FACE_COUNT
                                                 : UK_DL_FACE_COUNT_V4)
                   ? UK_DL_OK
                   : UK_DL_E_FACE;

    case UK_OP_FONT_SIZE: {
        if (size != 8)
            return UK_DL_E_CMD_SIZE;
        uint32_t px = uk_rd_u32(a);
        if (px == UK_DL_SIZE_DEFAULT)
            return UK_DL_OK;
        if (!lim->font_sizes)
            return px <= UK_FONT_PX_MAX ? UK_DL_OK : UK_DL_E_FONT_SIZE;
        for (uint32_t i = 0; i < lim->font_size_count; i++)
            if (lim->font_sizes[i] == px)
                return UK_DL_OK;
        return UK_DL_E_FONT_SIZE;
    }

    case UK_OP_TEXT: {
        if (size < 20)
            return UK_DL_E_CMD_SIZE;
        uint32_t len = uk_rd_u32(a + 12);
        if (len > LK_TEXT_MAX)
            return UK_DL_E_TEXT;
        if (size != 20u + uk_pad4(len))
            return UK_DL_E_CMD_SIZE;
        if (!coord_ok(uk_rd_i32(a)) || !coord_ok(uk_rd_i32(a + 4)))
            return UK_DL_E_COORD;
        if (!color_ok(uk_rd_u32(a + 8)))
            return UK_DL_E_COLOR;
        const uint8_t *s = a + 16;
        for (uint32_t i = len; i < uk_pad4(len); i++)
            if (s[i] != 0)
                return UK_DL_E_TEXT;
        return uk_utf8_valid(s, len) ? UK_DL_OK : UK_DL_E_TEXT;
    }
    }
    return UK_DL_E_BAD_OP;
}

/*
 * Drawing cost. Each command is charged roughly the pixels it can touch
 * once clipped to [0, W) x [0, H), plus per-row and per-glyph overheads.
 * The estimate only has to be an upper bound of the right order: it
 * stops a list from making every frame slow.
 */
#define COST_PER_TEXT_BYTE 320u /* glyph lookup + up to 16x16 bit tests,
                                   scaled by the area of larger sizes */
#define COST_PER_ROW       8u

static uint64_t clip_len(int64_t a, int64_t len, int64_t max)
{
    int64_t lo = a < 0 ? 0 : a;
    int64_t hi = a + len < max ? a + len : max;
    return hi > lo ? (uint64_t)(hi - lo) : 0;
}

static uint64_t line_cost(int64_t x0, int64_t y0, int64_t x1, int64_t y1,
                          uint64_t longest)
{
    uint64_t dx = (uint64_t)(x1 > x0 ? x1 - x0 : x0 - x1);
    uint64_t dy = (uint64_t)(y1 > y0 ? y1 - y0 : y0 - y1);
    uint64_t d = (dx > dy ? dx : dy) + 1;
    return 1 + (d < longest ? d : longest);
}

/* Text at size px (0: unknown, costed as 16): each byte may draw a glyph
 * of about px x px, and never less than Unifont's 16 x 16. */
static uint64_t text_byte_cost(uint32_t px)
{
    uint64_t e = px > 16 ? px : 16;
    return COST_PER_TEXT_BYTE * e * e / 256u;
}

static uint64_t cmd_cost(const uint8_t *p, uint16_t op, int64_t W, int64_t H,
                         uint32_t text_px, uk_dl_handle_fn has_bitmap,
                         void *ud)
{
    const uint8_t *a = p + UK_DL_CMD_HEADER;
    uint64_t longest = (uint64_t)(W > H ? W : H);

    switch ((uk_dl_op)op) {
    case UK_OP_CLEAR:
        return 1 + (uint64_t)W * (uint64_t)H;
    case UK_OP_PIXEL:
        return 1;
    case UK_OP_LINE:
        return line_cost(uk_rd_i32(a), uk_rd_i32(a + 4), uk_rd_i32(a + 8),
                         uk_rd_i32(a + 12), longest);
    case UK_OP_RECT:
    case UK_OP_FILL_RECT:
    case UK_OP_ELLIPSE:
    case UK_OP_FILL_ELLIPSE: {
        uint64_t cw = clip_len(uk_rd_i32(a), uk_rd_i32(a + 8), W);
        uint64_t ch = clip_len(uk_rd_i32(a + 4), uk_rd_i32(a + 12), H);
        if (op == UK_OP_RECT)
            return 1 + 2 * cw + 2 * ch;
        if (op == UK_OP_FILL_RECT)
            return 1 + cw * ch;
        if (op == UK_OP_ELLIPSE)
            return 1 + ch * COST_PER_ROW + 2 * cw + 2 * ch;
        return 1 + ch * COST_PER_ROW + cw * ch;
    }
    case UK_OP_POLYGON:
    case UK_OP_FILL_POLYGON: {
        uint32_t n = uk_rd_u32(a + 4);
        const uint8_t *pts = a + 8;
        if (op == UK_OP_POLYGON) {
            uint64_t c = 1;
            for (uint32_t i = 0; i < n; i++) {
                uint32_t j = (i + 1 == n) ? 0 : i + 1;
                c += line_cost(uk_rd_i32(pts + 8 * i), uk_rd_i32(pts + 8 * i + 4),
                               uk_rd_i32(pts + 8 * j), uk_rd_i32(pts + 8 * j + 4),
                               longest);
            }
            return c;
        }
        int64_t x0 = INT64_MAX, x1 = INT64_MIN, y0 = INT64_MAX, y1 = INT64_MIN;
        for (uint32_t i = 0; i < n; i++) {
            int64_t x = uk_rd_i32(pts + 8 * i), y = uk_rd_i32(pts + 8 * i + 4);
            x0 = x < x0 ? x : x0;
            x1 = x > x1 ? x : x1;
            y0 = y < y0 ? y : y0;
            y1 = y > y1 ? y : y1;
        }
        uint64_t cw = clip_len(x0, x1 - x0, W), ch = clip_len(y0, y1 - y0, H);
        /* Every clipped row scans all edges and sorts the crossings. */
        return 1 + ch * (4u * n + COST_PER_ROW) + cw * ch;
    }
    case UK_OP_BITMAP: {
        /* The bitmap's visible area; a full client area if unknown. */
        int32_t bw, bh;
        if (!has_bitmap || !has_bitmap(ud, uk_rd_u32(a), &bw, &bh))
            return 1 + (uint64_t)W * (uint64_t)H;
        return 1 + clip_len(uk_rd_i32(a + 4), bw, W) *
                   clip_len(uk_rd_i32(a + 8), bh, H);
    }
    case UK_OP_TEXT:
        return 1 + (uint64_t)uk_rd_u32(a + 12) * text_byte_cost(text_px);
    case UK_OP_CLIP:
    case UK_OP_FONT:
    case UK_OP_FONT_SIZE:
        return 1;
    case UK_OP_FILL_RECT_VGRADIENT:
        return 1 + clip_len(uk_rd_i32(a), uk_rd_i32(a + 8), W) *
                   clip_len(uk_rd_i32(a + 4), uk_rd_i32(a + 12), H);
    }
    return 1;
}

uint64_t uk_dl_cost(const void *buf, size_t len, int32_t area_w,
                    int32_t area_h, uk_dl_handle_fn has_bitmap, void *ud)
{
    const uint8_t *b = buf;
    uint64_t cost = 0;
    if (!b || len < UK_DL_HEADER_SIZE)
        return 0;
    uint32_t count = uk_rd_u32(b + 8);
    size_t off = UK_DL_HEADER_SIZE;
    uint32_t px = 0;
    for (uint32_t k = 0; k < count && off + UK_DL_CMD_HEADER <= len; k++) {
        uint16_t op = uk_rd_u16(b + off);
        if (op == UK_OP_FONT_SIZE)
            px = uk_rd_u32(b + off + UK_DL_CMD_HEADER);
        cost += cmd_cost(b + off, op, area_w, area_h, px, has_bitmap, ud);
        off += uk_rd_u16(b + off + 2);
    }
    return cost;
}

void uk_dl_for_each_bitmap(const void *buf, size_t len,
                           void (*fn)(void *ud, uint32_t handle), void *ud)
{
    const uint8_t *b = buf;
    if (!b || len < UK_DL_HEADER_SIZE)
        return;
    uint32_t count = uk_rd_u32(b + 8);
    size_t off = UK_DL_HEADER_SIZE;
    for (uint32_t k = 0; k < count && off + UK_DL_CMD_HEADER <= len; k++) {
        if (uk_rd_u16(b + off) == UK_OP_BITMAP)
            fn(ud, uk_rd_u32(b + off + UK_DL_CMD_HEADER));
        off += uk_rd_u16(b + off + 2);
    }
}

uk_dl_status uk_dl_validate(const void *buf, size_t len,
                            const uk_dl_limits *limits,
                            uk_dl_handle_fn has_bitmap, void *ud,
                            uk_dl_error *err)
{
    const uint8_t *b = buf;
    uk_dl_limits lim = limits ? *limits : uk_dl_default_limits();
    uk_dl_status st = UK_DL_OK;
    uint32_t off = 0, idx = 0;
    uint64_t cost = 0;
    uint32_t px = lim.default_px; /* size of TEXT, for its cost */

    if (!b || len < UK_DL_HEADER_SIZE) {
        st = UK_DL_E_TOO_SMALL;
        goto out;
    }
    if (len > lim.max_bytes || len > UINT32_MAX) {
        st = UK_DL_E_TOO_LARGE;
        goto out;
    }
    if (uk_rd_u32(b) != UK_DL_MAGIC) {
        st = UK_DL_E_MAGIC;
        goto out;
    }
    uint16_t version = uk_rd_u16(b + 4);
    if (version < 1 || version > UK_DL_VERSION) {
        st = UK_DL_E_VERSION;
        goto out;
    }
    if (uk_rd_u16(b + 6) != 0) {
        st = UK_DL_E_FLAGS;
        goto out;
    }
    if (uk_rd_u32(b + 12) != len || (len & 3u) != 0) {
        st = UK_DL_E_SIZE_MISMATCH;
        goto out;
    }
    uint32_t count = uk_rd_u32(b + 8);
    if (count > lim.max_cmds) {
        st = UK_DL_E_TOO_MANY_CMDS;
        goto out;
    }

    off = UK_DL_HEADER_SIZE;
    for (idx = 0; idx < count; idx++) {
        if (len - off < UK_DL_CMD_HEADER) {
            st = UK_DL_E_CMD_TRUNCATED;
            goto out;
        }
        uint16_t op = uk_rd_u16(b + off);
        uint32_t size = uk_rd_u16(b + off + 2);
        if (size < UK_DL_CMD_HEADER || (size & 3u) != 0) {
            st = UK_DL_E_CMD_SIZE;
            goto out;
        }
        if (len - off < size) {
            st = UK_DL_E_CMD_TRUNCATED;
            goto out;
        }
        /* Newer commands are unknown in an older list. */
        if (op < UK_OP_CLEAR ||
            op > (version >= 4   ? UK_OP_LAST_
                  : version == 3 ? UK_OP_LAST_V3_
                  : version == 2 ? UK_OP_LAST_V2_
                                 : UK_OP_LAST_V1_)) {
            st = UK_DL_E_BAD_OP;
            goto out;
        }
        st = check_cmd(&lim, version, b + off, op, size, has_bitmap, ud);
        if (st != UK_DL_OK)
            goto out;
        if (op == UK_OP_FONT_SIZE) {
            px = uk_rd_u32(b + off + UK_DL_CMD_HEADER);
            if (px == UK_DL_SIZE_DEFAULT)
                px = lim.default_px;
        }
        if (lim.max_cost) {
            cost += cmd_cost(b + off, op, lim.area_w, lim.area_h, px,
                             has_bitmap, ud);
            if (cost > lim.max_cost) {
                st = UK_DL_E_TOO_COSTLY;
                goto out;
            }
        }
        off += size;
    }
    if (off != len)
        st = UK_DL_E_TRAILING;

out:
    if (err) {
        err->status = st;
        err->offset = off;
        err->cmd_index = idx;
    }
    return st;
}

const char *uk_dl_status_str(uk_dl_status s)
{
    switch (s) {
    case UK_DL_OK:              return "ok";
    case UK_DL_E_TOO_SMALL:     return "list too small";
    case UK_DL_E_TOO_LARGE:     return "list exceeds byte limit";
    case UK_DL_E_MAGIC:         return "bad magic";
    case UK_DL_E_VERSION:       return "unsupported version";
    case UK_DL_E_FLAGS:         return "reserved flags set";
    case UK_DL_E_SIZE_MISMATCH: return "header size does not match buffer";
    case UK_DL_E_TOO_MANY_CMDS: return "list exceeds command limit";
    case UK_DL_E_CMD_TRUNCATED: return "command truncated";
    case UK_DL_E_CMD_SIZE:      return "bad command size";
    case UK_DL_E_BAD_OP:        return "unknown opcode";
    case UK_DL_E_COORD:         return "coordinate out of range";
    case UK_DL_E_DIMENSION:     return "dimension out of range";
    case UK_DL_E_COLOR:         return "color has non-zero high byte";
    case UK_DL_E_POINT_COUNT:   return "bad polygon point count";
    case UK_DL_E_TEXT:          return "bad text payload";
    case UK_DL_E_HANDLE:        return "unknown bitmap handle";
    case UK_DL_E_TRAILING:      return "trailing bytes after last command";
    case UK_DL_E_TOO_COSTLY:    return "list exceeds drawing-cost budget";
    case UK_DL_E_FACE:          return "unknown font face";
    case UK_DL_E_FONT_SIZE:     return "font size not offered";
    }
    return "unknown status";
}
