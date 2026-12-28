/* SPDX-License-Identifier: MIT */
#include "uk_text.h"

#include <stddef.h>

#include "uk_unidata.h"

#define REPLACEMENT 0xFFFDu

/*
 * Supported writing systems: left-to-right scripts that need no shaping,
 * i.e. Latin, Greek, Cyrillic, CJK (including precomposed Hangul) plus
 * punctuation and symbols; beyond the BMP, a few such historic scripts,
 * mathematical letters, symbols and emoji (one monochrome glyph each:
 * sequences are not joined), and the CJK extensions. Everything else
 * (RTL, Indic and other shaping scripts, conjoining Jamo, vertical-only
 * scripts) renders as U+FFFD.
 */
static const uk_uni_range supported[] = {
    { 0x0020, 0x007E }, /* Basic Latin */
    { 0x00A0, 0x036F }, /* Latin-1 .. Latin Ext-B, IPA, modifiers, marks */
    { 0x0370, 0x052F }, /* Greek, Cyrillic, Cyrillic Supplement */
    { 0x1AB0, 0x1AFF }, /* Combining Diacritical Marks Extended */
    { 0x1C80, 0x1C8F }, /* Cyrillic Extended-C */
    { 0x1D00, 0x1FFF }, /* Phonetic ext, marks supp, Latin/Greek ext */
    { 0x2000, 0x2BFF }, /* Punctuation, symbols, arrows, box drawing */
    { 0x2C60, 0x2C7F }, /* Latin Extended-C */
    { 0x2DE0, 0x2E7F }, /* Cyrillic Ext-A, Supplemental Punctuation */
    { 0x2E80, 0x2FDF }, /* CJK Radicals, Kangxi */
    { 0x2FF0, 0x312F }, /* IDC, CJK punctuation, kana, Bopomofo */
    { 0x3130, 0x318F }, /* Hangul Compatibility Jamo */
    { 0x3190, 0x4DBF }, /* Kanbun .. CJK Extension A */
    { 0x4DC0, 0x9FFF }, /* Yijing, CJK Unified Ideographs */
    { 0xA640, 0xA69F }, /* Cyrillic Extended-B */
    { 0xA700, 0xA7FF }, /* Modifier Tone Letters, Latin Extended-D */
    { 0xAB30, 0xAB6F }, /* Latin Extended-E */
    { 0xAC00, 0xD7A3 }, /* Hangul Syllables */
    { 0xF900, 0xFAFF }, /* CJK Compatibility Ideographs */
    { 0xFB00, 0xFB06 }, /* Latin ligatures */
    { 0xFE10, 0xFE6F }, /* Vertical forms, half marks, CJK compat, small */
    { 0xFF00, 0xFFEF }, /* Halfwidth and Fullwidth Forms */
    { 0xFFFD, 0xFFFD },
    { 0x10000, 0x101FF }, /* Linear B, Aegean numbers, ancient symbols,
                             Phaistos Disc */
    { 0x10300, 0x1034F }, /* Old Italic, Gothic */
    { 0x10400, 0x1044F }, /* Deseret */
    { 0x1D400, 0x1D7FF }, /* Mathematical Alphanumeric Symbols */
    { 0x1F000, 0x1FBFF }, /* Game symbols, enclosed forms, pictographs,
                             emoji, arrows, legacy computing */
    { 0x20000, 0x3FFFF }, /* CJK Extensions B..J, compatibility supp. */
};

static bool in_ranges(const uk_uni_range *r, uint32_t n, uint32_t cp)
{
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (cp < r[mid].lo)
            hi = mid;
        else if (cp > r[mid].hi)
            lo = mid + 1;
        else
            return true;
    }
    return false;
}

bool uk_text_is_mark(uint32_t cp)
{
    return in_ranges(uk_uni_marks, uk_uni_marks_count, cp);
}

bool uk_text_is_supported(uint32_t cp)
{
    return in_ranges(supported, sizeof supported / sizeof supported[0], cp);
}

/* Controls, format characters, and variation selectors (the variants
 * they choose are not in any font here: the base is drawn as is). */
static bool is_skipped(uint32_t cp)
{
    return cp < 0x20 || (cp >= 0x7F && cp <= 0x9F) ||
           (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0xE0100 && cp <= 0xE01EF) ||
           in_ranges(uk_uni_format, uk_uni_format_count, cp);
}

uint32_t uk_text_compose(uint32_t base, uint32_t mark)
{
    uint32_t lo = 0, hi = uk_uni_compositions_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const uk_uni_compose *c = &uk_uni_compositions[mid];
        if (c->base == base && c->mark == mark)
            return c->composed;
        if (c->base < base || (c->base == base && c->mark < mark))
            lo = mid + 1;
        else
            hi = mid;
    }
    return 0;
}

/* Decode one code point from strict UTF-8. Invalid input (which the
 * validator rejects anyway) decodes as U+FFFD, consuming one byte. */
static uint32_t decode(const uint8_t *s, uint32_t len, uint32_t *i)
{
    uint8_t c = s[*i];
    uint32_t cp, n;
    if (c < 0x80) {
        (*i)++;
        return c;
    } else if ((c & 0xE0) == 0xC0) {
        n = 1;
        cp = c & 0x1Fu;
    } else if ((c & 0xF0) == 0xE0) {
        n = 2;
        cp = c & 0x0Fu;
    } else if ((c & 0xF8) == 0xF0) {
        n = 3;
        cp = c & 0x07u;
    } else {
        (*i)++;
        return REPLACEMENT;
    }
    if (len - *i - 1 < n) {
        (*i)++;
        return REPLACEMENT;
    }
    for (uint32_t k = 1; k <= n; k++) {
        uint8_t cc = s[*i + k];
        if ((cc & 0xC0) != 0x80) {
            (*i)++;
            return REPLACEMENT;
        }
        cp = (cp << 6) | (cc & 0x3Fu);
    }
    *i += n + 1;
    if ((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) ||
        (n == 3 && cp < 0x10000) || cp > 0x10FFFF ||
        (cp >= 0xD800 && cp <= 0xDFFF))
        return REPLACEMENT;
    return cp;
}

/* Built-in fallback when no font has U+FFFD: an 8x12 hollow box. */
static const uint8_t box_bits[12] = {
    0xFF, 0x81, 0x81, 0x81, 0x81, 0x81, 0x81, 0x81, 0x81, 0x81, 0x81, 0xFF,
};

static int find_glyph(const uk_fontset *fs, uint32_t cp, uk_glyph *g,
                      uint32_t *font)
{
    for (uint32_t i = 0; i < fs->count; i++)
        if (uk_font_glyph(fs->fonts[i], cp, g)) {
            if (font)
                *font = i;
            return 1;
        }
    return 0;
}

/* Glyph for cp, falling back to U+FFFD and then the built-in box. */
static void glyph_or_fallback(const uk_fontset *fs, uint32_t cp, uk_glyph *g,
                              uint32_t *font)
{
    if (find_glyph(fs, cp, g, font) || find_glyph(fs, REPLACEMENT, g, font))
        return;
    g->cp = REPLACEMENT;
    g->bits = box_bits;
    g->width = 8;
    g->height = 12;
    g->xoff = 0;
    g->yoff = 0;
    g->advance = 9;
    g->flags = 0;
    *font = UK_FONTSET_MAX; /* matches no font: never kerned */
}

void uk_fontset_bold(uk_fontset *out, const uk_font *const *bold,
                     uint32_t nbold, const uk_fontset *regular)
{
    out->count = 0;
    out->embolden = false;
    for (uint32_t i = 0; i < nbold && out->count < UK_FONTSET_MAX; i++)
        out->fonts[out->count++] = bold[i];
    for (uint32_t i = 0; regular && i < regular->count &&
                         out->count < UK_FONTSET_MAX; i++)
        out->fonts[out->count++] = regular->fonts[i];
}

int uk_text_line_height(const uk_fontset *fs)
{
    if (!fs || fs->count == 0)
        return 12;
    return uk_font_ascent(fs->fonts[0]) + uk_font_descent(fs->fonts[0]);
}

int64_t uk_text_layout(const uk_fontset *fs, const uint8_t *utf8,
                       uint32_t len, int64_t x, int64_t top,
                       uk_text_emit_fn emit, void *ud)
{
    static const uk_fontset empty = { { NULL }, 0, false };
    if (!fs)
        fs = &empty;
    int64_t baseline = top + (fs->count ? uk_font_ascent(fs->fonts[0]) : 10);
    int64_t pen = x;
    uint32_t prev_cp = 0, prev_font = UK_FONTSET_MAX;
    uint32_t i = 0;

    while (i < len) {
        uint32_t base = decode(utf8, len, &i);
        if (is_skipped(base))
            continue;

        /* Gather this cluster's marks. Count them all, keep the first
         * UK_TEXT_MAX_MARKS. */
        uint32_t marks[UK_TEXT_MAX_MARKS];
        uint32_t nmarks = 0;
        bool ok = uk_text_is_supported(base);
        while (i < len) {
            uint32_t save = i;
            uint32_t cp = decode(utf8, len, &i);
            if (is_skipped(cp))
                continue;
            if (!uk_text_is_mark(cp)) {
                i = save;
                break;
            }
            if (!uk_text_is_supported(cp))
                ok = false;
            if (nmarks < UK_TEXT_MAX_MARKS)
                marks[nmarks] = cp;
            nmarks++;
        }
        if (nmarks > UK_TEXT_MAX_MARKS || !ok) {
            base = REPLACEMENT;
            nmarks = 0;
        }

        /* Compose leading marks into the base where a font can draw it. */
        uk_glyph g;
        uint32_t first = 0;
        while (first < nmarks) {
            uint32_t c = uk_text_compose(base, marks[first]);
            if (!c || !find_glyph(fs, c, &g, NULL))
                break;
            base = c;
            first++;
        }

        uint32_t font;
        glyph_or_fallback(fs, base, &g, &font);
        if (font == prev_font && font < fs->count)
            pen += uk_font_kern(fs->fonts[font], prev_cp, g.cp);
        int64_t base_x = pen;
        if (emit)
            emit(ud, &g, base_x, baseline);
        pen += g.advance;
        prev_cp = g.cp;
        prev_font = font;

        for (uint32_t m = first; m < nmarks; m++) {
            uk_glyph mg;
            uint32_t mf;
            if (!find_glyph(fs, marks[m], &mg, &mf))
                continue; /* an undrawable mark is dropped */
            if (!emit)
                continue;
            if (mg.flags & UK_GLYPH_MARK)
                emit(ud, &mg, pen, baseline);
            else
                emit(ud, &mg, base_x + ((int64_t)g.advance - mg.advance) / 2,
                     baseline);
        }
    }
    return pen - x;
}
