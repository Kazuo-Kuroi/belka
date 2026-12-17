/* SPDX-License-Identifier: MIT */
/*
 * ukfontc - compile a BDF bitmap font into Ukiyo-e's .ukf format.
 *
 *   ukfontc -o out.ukf [-c combining.txt] [-k kerning.txt] in.bdf
 *   ukfontc -o out.ukf [-c combining.txt] in.hex
 *
 * in.hex: GNU Unifont's own format, lines "XXXX:bitmap" (code point in
 *   hex; 16 rows of 8 or 16 pixels, 32 or 64 hex digits). Glyphs are
 *   whole cells advancing their width, with Unifont's line metrics
 *   (ascent 14, descent 2), as in its BDF.
 * combining.txt: lines "XXXX:offset" (Unifont format). Each listed glyph
 *   becomes a combining mark: zero advance, drawn `offset` pixels from
 *   the pen (e.g. -8 overlays the previous 8-pixel cell).
 * kerning.txt: lines "XXXX YYYY adjust" (hex, hex, decimal); '#' starts a
 *   comment.
 *
 * Build-time tool only; it trusts nothing and fails on malformed input.
 */
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/common/uk_font.h"

typedef struct {
    uint32_t cp;
    uint32_t off;
    int      w, h, xoff, yoff, adv;
    unsigned flags;
} glyph;

typedef struct {
    uint32_t l, r;
    int      adj;
} kern;

static const char *g_file;
static long g_line;
static char *g_tmp; /* output being written, removed on failure */

static void die(const char *fmt, ...)
{
    va_list ap;
    if (g_tmp)
        remove(g_tmp);
    fprintf(stderr, "ukfontc: %s:%ld: ", g_file ? g_file : "-", g_line);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

static void *xrealloc(void *p, size_t n)
{
    p = realloc(p, n);
    if (!p)
        die("out of memory");
    return p;
}

static glyph   *glyphs;
static size_t   nglyphs, capglyphs;
static uint8_t *bits;
static size_t   nbits, capbits;
static kern    *kerns;
static size_t   nkerns, capkerns;
static int      ascent = -1, descent = -1;

static int hexval(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    c = tolower(c);
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

static int starts(const char *s, const char *kw)
{
    size_t n = strlen(kw);
    return strncmp(s, kw, n) == 0 && (s[n] == ' ' || s[n] == '\n' ||
                                      s[n] == '\r' || s[n] == '\0');
}

static void read_bdf(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[1024];
    glyph cur;
    int in_char = 0, in_bitmap = 0, row = 0, have_bbx = 0, have_dw = 0;
    long enc = -1;

    if (!f)
        die("cannot open: %s", strerror(errno));
    g_file = path;
    g_line = 0;
    memset(&cur, 0, sizeof cur);

    while (fgets(line, sizeof line, f)) {
        g_line++;
        if (!strchr(line, '\n') && !feof(f))
            die("line too long");
        if (in_bitmap) {
            if (starts(line, "ENDCHAR")) {
                if (row != cur.h)
                    die("bitmap has %d rows, BBX says %d", row, cur.h);
                in_bitmap = in_char = 0;
                if (enc < 0)
                    continue; /* unencoded glyph */
                if (nglyphs == capglyphs) {
                    capglyphs = capglyphs ? capglyphs * 2 : 1024;
                    glyphs = xrealloc(glyphs, capglyphs * sizeof *glyphs);
                }
                glyphs[nglyphs++] = cur;
                continue;
            }
            if (row >= cur.h)
                die("too many bitmap rows");
            int bpr = (cur.w + 7) / 8;
            for (int b = 0; b < bpr; b++) {
                int hi = hexval((unsigned char)line[2 * b]);
                int lo = hi < 0 ? -1 : hexval((unsigned char)line[2 * b + 1]);
                if (hi < 0 || lo < 0)
                    die("bad bitmap row");
                uint8_t v = (uint8_t)(hi << 4 | lo);
                /* Clear padding bits beyond the glyph width. */
                if (b == bpr - 1 && (cur.w & 7))
                    v &= (uint8_t)(0xFF << (8 - (cur.w & 7)));
                if (nbits == capbits) {
                    capbits = capbits ? capbits * 2 : 65536;
                    bits = xrealloc(bits, capbits);
                }
                bits[nbits++] = v;
            }
            row++;
            continue;
        }
        if (starts(line, "FONT_ASCENT")) {
            if (sscanf(line, "FONT_ASCENT %d", &ascent) != 1)
                die("bad FONT_ASCENT");
        } else if (starts(line, "FONT_DESCENT")) {
            if (sscanf(line, "FONT_DESCENT %d", &descent) != 1)
                die("bad FONT_DESCENT");
        } else if (starts(line, "STARTCHAR")) {
            if (in_char)
                die("nested STARTCHAR");
            in_char = 1;
            have_bbx = have_dw = 0;
            enc = -1;
            memset(&cur, 0, sizeof cur);
        } else if (in_char && starts(line, "ENCODING")) {
            if (sscanf(line, "ENCODING %ld", &enc) != 1)
                die("bad ENCODING");
            if (enc > 0x10FFFF)
                die("ENCODING out of range");
            cur.cp = enc < 0 ? 0 : (uint32_t)enc;
        } else if (in_char && starts(line, "DWIDTH")) {
            int dy;
            if (sscanf(line, "DWIDTH %d %d", &cur.adv, &dy) != 2 || dy != 0 ||
                cur.adv < 0 || cur.adv > 255)
                die("bad DWIDTH");
            have_dw = 1;
        } else if (in_char && starts(line, "BBX")) {
            if (sscanf(line, "BBX %d %d %d %d", &cur.w, &cur.h, &cur.xoff,
                       &cur.yoff) != 4 ||
                cur.w < 0 || cur.h < 0 || cur.w > UK_FONT_MAX_GLYPH ||
                cur.h > UK_FONT_MAX_GLYPH)
                die("bad BBX");
            have_bbx = 1;
        } else if (in_char && starts(line, "BITMAP")) {
            if (!have_bbx || !have_dw)
                die("BITMAP before BBX/DWIDTH");
            in_bitmap = 1;
            row = 0;
            cur.off = (uint32_t)nbits;
        }
    }
    if (in_char)
        die("unterminated glyph");
    if (ascent < 0 || descent < 0)
        die("missing FONT_ASCENT/FONT_DESCENT");
    fclose(f);
}

static char *clean(char *s);

static void add_bits(uint8_t v)
{
    if (nbits == capbits) {
        capbits = capbits ? capbits * 2 : 65536;
        bits = xrealloc(bits, capbits);
    }
    bits[nbits++] = v;
}

static void read_hex(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[256];
    if (!f)
        die("cannot open: %s", strerror(errno));
    g_file = path;
    g_line = 0;
    ascent = 14;
    descent = 2;
    while (fgets(line, sizeof line, f)) {
        g_line++;
        if (!strchr(line, '\n') && !feof(f))
            die("line too long");
        char *s = clean(line), *colon;
        if (!s)
            continue;
        if (!(colon = strchr(s, ':')) || colon == s || colon - s > 6)
            die("bad hex line");
        unsigned long cp = 0;
        for (char *p = s; p < colon; p++) {
            int v = hexval((unsigned char)*p);
            if (v < 0)
                die("bad code point");
            cp = cp << 4 | (unsigned long)v;
        }
        if (cp > 0x10FFFF)
            die("code point out of range");
        size_t n = strlen(colon + 1);
        if (n != 32 && n != 64)
            die("bitmap of %zu digits: 32 or 64 expected", n);
        glyph g;
        memset(&g, 0, sizeof g);
        g.cp = (uint32_t)cp;
        g.off = (uint32_t)nbits;
        g.w = g.adv = n == 32 ? 8 : 16;
        g.h = 16;
        g.yoff = -2;
        for (size_t i = 0; i < n; i += 2) {
            int hi = hexval((unsigned char)colon[1 + i]);
            int lo = hi < 0 ? -1 : hexval((unsigned char)colon[2 + i]);
            if (hi < 0 || lo < 0)
                die("bad bitmap");
            add_bits((uint8_t)(hi << 4 | lo));
        }
        if (nglyphs == capglyphs) {
            capglyphs = capglyphs ? capglyphs * 2 : 1024;
            glyphs = xrealloc(glyphs, capglyphs * sizeof *glyphs);
        }
        glyphs[nglyphs++] = g;
    }
    fclose(f);
}

static int cmp_glyph(const void *a, const void *b)
{
    uint32_t x = ((const glyph *)a)->cp, y = ((const glyph *)b)->cp;
    return (x > y) - (x < y);
}

static glyph *find(uint32_t cp)
{
    glyph key;
    key.cp = cp;
    return bsearch(&key, glyphs, nglyphs, sizeof *glyphs, cmp_glyph);
}

/* Strip comments and trailing whitespace; return NULL for blank lines. */
static char *clean(char *s)
{
    char *h = strchr(s, '#');
    if (h)
        *h = '\0';
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1]))
        s[--n] = '\0';
    while (isspace((unsigned char)*s))
        s++;
    return *s ? s : NULL;
}

static void read_combining(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[256];
    if (!f)
        die("cannot open %s: %s", path, strerror(errno));
    g_file = path;
    g_line = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long cp;
        int off;
        char *s;
        g_line++;
        if (!(s = clean(line)))
            continue;
        if (sscanf(s, "%lx:%d", &cp, &off) != 2 || cp > 0x10FFFF)
            die("bad combining line");
        glyph *g = find((uint32_t)cp);
        if (!g)
            continue; /* listed mark not in this font */
        g->xoff += off;
        g->adv = 0;
        g->flags |= UK_GLYPH_MARK;
    }
    fclose(f);
}

static int cmp_kern(const void *a, const void *b)
{
    const kern *x = a, *y = b;
    if (x->l != y->l)
        return (x->l > y->l) - (x->l < y->l);
    return (x->r > y->r) - (x->r < y->r);
}

static void read_kerning(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[256];
    if (!f)
        die("cannot open %s: %s", path, strerror(errno));
    g_file = path;
    g_line = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long l, r;
        int adj;
        char *s;
        g_line++;
        if (!(s = clean(line)))
            continue;
        if (sscanf(s, "%lx %lx %d", &l, &r, &adj) != 3 || l > 0x10FFFF ||
            r > 0x10FFFF || adj < -UK_FONT_MAX_KERN || adj > UK_FONT_MAX_KERN)
            die("bad kerning line");
        if (nkerns == capkerns) {
            capkerns = capkerns ? capkerns * 2 : 256;
            kerns = xrealloc(kerns, capkerns * sizeof *kerns);
        }
        kerns[nkerns].l = (uint32_t)l;
        kerns[nkerns].r = (uint32_t)r;
        kerns[nkerns].adj = adj;
        nkerns++;
    }
    fclose(f);
}

static void put16(FILE *f, uint32_t v)
{
    fputc((int)(v & 0xFF), f);
    fputc((int)((v >> 8) & 0xFF), f);
}

static void put32(FILE *f, uint32_t v)
{
    put16(f, v & 0xFFFF);
    put16(f, v >> 16);
}

int main(int argc, char **argv)
{
    const char *out = NULL, *comb = NULL, *kpath = NULL, *in = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc)
            out = argv[++i];
        else if (!strcmp(argv[i], "-c") && i + 1 < argc)
            comb = argv[++i];
        else if (!strcmp(argv[i], "-k") && i + 1 < argc)
            kpath = argv[++i];
        else if (argv[i][0] != '-' && !in)
            in = argv[i];
        else {
            fprintf(stderr,
                    "usage: ukfontc -o out.ukf [-c combining.txt] "
                    "[-k kerning.txt] in.bdf|in.hex\n");
            return 2;
        }
    }
    if (!out || !in) {
        fprintf(stderr, "ukfontc: need -o and an input file\n");
        return 2;
    }

    size_t inlen = strlen(in);
    if (inlen > 4 && !strcmp(in + inlen - 4, ".hex"))
        read_hex(in);
    else
        read_bdf(in);
    qsort(glyphs, nglyphs, sizeof *glyphs, cmp_glyph);
    g_file = in;
    g_line = 0;
    for (size_t i = 1; i < nglyphs; i++)
        if (glyphs[i].cp == glyphs[i - 1].cp)
            die("duplicate glyph U+%04lX", (unsigned long)glyphs[i].cp);
    if (comb)
        read_combining(comb);
    if (kpath) {
        read_kerning(kpath);
        qsort(kerns, nkerns, sizeof *kerns, cmp_kern);
        for (size_t i = 1; i < nkerns; i++)
            if (!cmp_kern(&kerns[i], &kerns[i - 1]))
                die("duplicate kerning pair");
    }
    for (size_t i = 0; i < nglyphs; i++)
        if (glyphs[i].xoff < -128 || glyphs[i].xoff > 127 ||
            glyphs[i].yoff < -128 || glyphs[i].yoff > 127)
            die("glyph U+%04lX offset out of range",
                (unsigned long)glyphs[i].cp);
    if (ascent > 1024 || descent > 1024)
        die("ascent/descent out of range");

    /* Written beside the target and renamed over it: running servers and
     * clients map the old file, and must keep seeing it whole. */
    size_t tlen = strlen(out) + 8;
    char *tmp = malloc(tlen);
    if (!tmp)
        die("out of memory");
    snprintf(tmp, tlen, "%s.tmp", out);
    FILE *f = fopen(tmp, "wb");
    if (!f)
        die("cannot write %s: %s", tmp, strerror(errno));
    g_tmp = tmp;
    put32(f, UK_FONT_MAGIC);
    put16(f, UK_FONT_VERSION);
    put16(f, 0);
    put16(f, (uint32_t)ascent);
    put16(f, (uint32_t)descent);
    put32(f, (uint32_t)nglyphs);
    put32(f, (uint32_t)nkerns);
    put32(f, (uint32_t)nbits);
    put32(f, 0);
    put32(f, 0);
    for (size_t i = 0; i < nglyphs; i++) {
        const glyph *g = &glyphs[i];
        put32(f, g->cp);
        put32(f, g->off);
        fputc(g->w, f);
        fputc(g->h, f);
        fputc((uint8_t)(int8_t)g->xoff, f);
        fputc((uint8_t)(int8_t)g->yoff, f);
        fputc(g->adv, f);
        fputc((int)g->flags, f);
        put16(f, 0);
    }
    for (size_t i = 0; i < nkerns; i++) {
        put32(f, kerns[i].l);
        put32(f, kerns[i].r);
        put16(f, (uint32_t)(uint16_t)(int16_t)kerns[i].adj);
        put16(f, 0);
    }
    if (nbits && fwrite(bits, 1, nbits, f) != nbits)
        die("write failed");
    if (fclose(f) != 0)
        die("write failed");
    if (rename(tmp, out) != 0)
        die("cannot rename %s to %s: %s", tmp, out, strerror(errno));
    g_tmp = NULL;
    free(tmp);
    return 0;
}
