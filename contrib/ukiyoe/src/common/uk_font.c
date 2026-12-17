/* SPDX-License-Identifier: MIT */
/*
 * uk_font.c - loading and looking up compiled fonts.
 *
 * A font file is mapped read-only where the system has mmap, so every
 * process using a font shares one copy in the page cache, and only the
 * pages actually drawn from are read. Elsewhere it is read into memory.
 *
 * The whole file is validated when loaded, and every lookup checks the
 * record it returns again: a mapped file rewritten in place afterwards can
 * then give wrong glyphs but never an access outside the font. (Truncating
 * a mapped file makes later reads fault, so font files are replaced by
 * renaming a new file over them, as ukfontc does.)
 */
#define _POSIX_C_SOURCE 200809L

#include "uk_font.h"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#if defined(_POSIX_MAPPED_FILES) && _POSIX_MAPPED_FILES > 0
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#define UK_FONT_MMAP 1
#endif

#define UK_FONT_MAX_FILE (64u << 20)

struct uk_font {
    uint8_t       *buf;
    size_t         len;
    int            mapped; /* buf is a mapping, not malloc'd */
    uint32_t       bitmap_size;
    uint16_t       ascent, descent;
    uint32_t       nglyphs, nkerns;
    const uint8_t *glyphs;
    const uint8_t *kerns;
    const uint8_t *bitmap;
};

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* Validate buf and make a font of it; NULL (without freeing buf) on error. */
static uk_font *parse(uint8_t *buf, size_t len)
{
    uk_font *f = NULL;
    if (!buf || len < UK_FONT_HEADER_SIZE)
        goto fail;
    if (le32(buf) != UK_FONT_MAGIC || le16(buf + 4) != UK_FONT_VERSION ||
        le16(buf + 6) != 0 || le32(buf + 24) != 0 || le32(buf + 28) != 0)
        goto fail;

    uint32_t ng = le32(buf + 12), nk = le32(buf + 16), bsize = le32(buf + 20);
    uint64_t need = (uint64_t)UK_FONT_HEADER_SIZE +
                    (uint64_t)ng * UK_FONT_GLYPH_SIZE +
                    (uint64_t)nk * UK_FONT_KERN_SIZE + bsize;
    if (need != len)
        goto fail;

    f = calloc(1, sizeof *f);
    if (!f)
        goto fail;
    f->buf = buf;
    f->len = len;
    f->bitmap_size = bsize;
    f->ascent = le16(buf + 8);
    f->descent = le16(buf + 10);
    f->nglyphs = ng;
    f->nkerns = nk;
    f->glyphs = buf + UK_FONT_HEADER_SIZE;
    f->kerns = f->glyphs + (size_t)ng * UK_FONT_GLYPH_SIZE;
    f->bitmap = f->kerns + (size_t)nk * UK_FONT_KERN_SIZE;
    if (f->ascent > 1024 || f->descent > 1024)
        goto fail;

    /* Validate every glyph record so lookups never need bounds checks. */
    for (uint32_t i = 0; i < ng; i++) {
        const uint8_t *g = f->glyphs + (size_t)i * UK_FONT_GLYPH_SIZE;
        uint32_t cp = le32(g), off = le32(g + 4);
        uint8_t w = g[8], h = g[9];
        if (cp > 0x10FFFF || w > UK_FONT_MAX_GLYPH || h > UK_FONT_MAX_GLYPH)
            goto fail;
        if (i > 0 && le32(g - UK_FONT_GLYPH_SIZE) >= cp)
            goto fail;
        if ((g[13] & ~UK_GLYPH_MARK) != 0 || le16(g + 14) != 0)
            goto fail;
        uint64_t gsize = (uint64_t)h * ((w + 7u) / 8u);
        if ((uint64_t)off + gsize > bsize)
            goto fail;
    }
    for (uint32_t i = 0; i < nk; i++) {
        const uint8_t *k = f->kerns + (size_t)i * UK_FONT_KERN_SIZE;
        int adj = (int16_t)le16(k + 8);
        if (le16(k + 10) != 0 || adj < -UK_FONT_MAX_KERN ||
            adj > UK_FONT_MAX_KERN)
            goto fail;
        if (i > 0) {
            const uint8_t *p = k - UK_FONT_KERN_SIZE;
            uint64_t a = ((uint64_t)le32(p) << 32) | le32(p + 4);
            uint64_t b = ((uint64_t)le32(k) << 32) | le32(k + 4);
            if (a >= b)
                goto fail;
        }
    }
    return f;

fail:
    free(f);
    return NULL;
}

uk_font *uk_font_load_buffer(uint8_t *buf, size_t len)
{
    uk_font *f = parse(buf, len);
    if (!f)
        free(buf);
    return f;
}

static uk_font *load_read(const char *path)
{
    FILE *fp = fopen(path, "rb");
    uint8_t *buf = NULL;
    long n;
    if (!fp)
        return NULL;
    if (fseek(fp, 0, SEEK_END) != 0 || (n = ftell(fp)) < 0 ||
        fseek(fp, 0, SEEK_SET) != 0 || (unsigned long)n > UK_FONT_MAX_FILE)
        goto fail;
    buf = malloc(n ? (size_t)n : 1);
    if (!buf || fread(buf, 1, (size_t)n, fp) != (size_t)n)
        goto fail;
    fclose(fp);
    return uk_font_load_buffer(buf, (size_t)n);
fail:
    free(buf);
    fclose(fp);
    return NULL;
}

uk_font *uk_font_load_file(const char *path)
{
#ifdef UK_FONT_MMAP
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (fd < 0)
        return NULL;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size < (off_t)UK_FONT_HEADER_SIZE ||
        (uint64_t)st.st_size > UK_FONT_MAX_FILE) {
        close(fd);
        return NULL;
    }
    size_t len = (size_t)st.st_size;
    void *m = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED)
        return load_read(path);
    uk_font *f = parse(m, len);
    if (!f) {
        munmap(m, len);
        return NULL;
    }
    f->mapped = 1;
    return f;
#else
    return load_read(path);
#endif
}

void uk_font_free(uk_font *f)
{
    if (!f)
        return;
#ifdef UK_FONT_MMAP
    if (f->mapped)
        munmap(f->buf, f->len);
    else
#endif
        free(f->buf);
    free(f);
}

int uk_font_ascent(const uk_font *f) { return f->ascent; }
int uk_font_descent(const uk_font *f) { return f->descent; }
uint32_t uk_font_glyph_count(const uk_font *f) { return f->nglyphs; }

int uk_font_glyph(const uk_font *f, uint32_t cp, uk_glyph *out)
{
    uint32_t lo = 0, hi = f->nglyphs;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const uint8_t *g = f->glyphs + (size_t)mid * UK_FONT_GLYPH_SIZE;
        uint32_t c = le32(g);
        if (c == cp) {
            /* Checked again: a mapped file may have changed since. */
            uint32_t off = le32(g + 4);
            uint8_t w = g[8], h = g[9];
            if (w > UK_FONT_MAX_GLYPH || h > UK_FONT_MAX_GLYPH ||
                (uint64_t)off + (uint64_t)h * ((w + 7u) / 8u) >
                    f->bitmap_size)
                return 0;
            out->cp = cp;
            out->bits = f->bitmap + off;
            out->width = g[8];
            out->height = g[9];
            out->xoff = (int8_t)g[10];
            out->yoff = (int8_t)g[11];
            out->advance = g[12];
            out->flags = g[13] & UK_GLYPH_MARK;
            return 1;
        }
        if (c < cp)
            lo = mid + 1;
        else
            hi = mid;
    }
    return 0;
}

int uk_font_kern(const uk_font *f, uint32_t left, uint32_t right)
{
    uint64_t key = ((uint64_t)left << 32) | right;
    uint32_t lo = 0, hi = f->nkerns;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const uint8_t *k = f->kerns + (size_t)mid * UK_FONT_KERN_SIZE;
        uint64_t c = ((uint64_t)le32(k) << 32) | le32(k + 4);
        if (c == key) {
            int adj = (int16_t)le16(k + 8);
            return adj < -UK_FONT_MAX_KERN   ? -UK_FONT_MAX_KERN
                   : adj > UK_FONT_MAX_KERN ? UK_FONT_MAX_KERN
                                             : adj;
        }
        if (c < key)
            lo = mid + 1;
        else
            hi = mid;
    }
    return 0;
}
