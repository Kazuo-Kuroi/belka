/* SPDX-License-Identifier: MIT */
/* lkw_utf8.c - UTF-8 and text helpers shared by the text widgets. */
#include <string.h>

#include "lkw_internal.h"

bool lkw__utf8_cont(unsigned char c) { return (c & 0xC0) == 0x80; }

size_t lkw__utf8_next(const char *s, size_t len, size_t i)
{
    if (i >= len)
        return len;
    i++;
    while (i < len && lkw__utf8_cont((unsigned char)s[i]))
        i++;
    return i;
}

size_t lkw__utf8_prev(const char *s, size_t i)
{
    if (i == 0)
        return 0;
    i--;
    while (i > 0 && lkw__utf8_cont((unsigned char)s[i]))
        i--;
    return i;
}

/* The code point at i (text is valid UTF-8). */
uint32_t lkw__utf8_decode(const char *s, size_t len, size_t i)
{
    const unsigned char *u = (const unsigned char *)s + i;
    size_t n = len - i;
    if (u[0] < 0x80 || n < 2)
        return u[0];
    if (u[0] < 0xE0)
        return (uint32_t)(u[0] & 0x1F) << 6 | (u[1] & 0x3F);
    if (u[0] < 0xF0 || n < 4)
        return n < 3 ? 0xFFFD
                     : (uint32_t)(u[0] & 0x0F) << 12 | (uint32_t)(u[1] & 0x3F) << 6 |
                           (u[2] & 0x3F);
    return (uint32_t)(u[0] & 0x07) << 18 | (uint32_t)(u[1] & 0x3F) << 12 |
           (uint32_t)(u[2] & 0x3F) << 6 | (u[3] & 0x3F);
}

bool lkw__is_mark(uint32_t c)
{
    return (c >= 0x300 && c <= 0x36F) || (c >= 0x1AB0 && c <= 0x1AFF) ||
           (c >= 0x1DC0 && c <= 0x1DFF) || (c >= 0x20D0 && c <= 0x20FF) ||
           (c >= 0xFE20 && c <= 0xFE2F);
}

bool lkw__word_char(uint32_t c)
{
    if (c < 0x80)
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
               (c >= 'a' && c <= 'z') || c == '_';
    return c != 0xA0 && c != 0x3000 && !(c >= 0x2000 && c <= 0x206F);
}

/* Text from untrusted input: valid UTF-8 only, other control characters
 * dropped. Single line: line breaks and tabs become spaces. Multi-line:
 * CR LF and CR become LF, a tab four spaces. out holds at least 4 * n
 * bytes. Returns the length. */
size_t lkw__clean_text(const char *in, size_t n, char *out, bool multiline)
{
    const unsigned char *u = (const unsigned char *)in;
    size_t k = 0;
    for (size_t i = 0; i < n;) {
        unsigned char c = u[i];
        size_t l = c < 0x80 ? 1 : (c >= 0xC2 && c < 0xE0) ? 2
                             : (c >= 0xE0 && c < 0xF0) ? 3
                             : (c >= 0xF0 && c < 0xF5) ? 4 : 0;
        bool ok = l > 0 && i + l <= n;
        for (size_t j = 1; ok && j < l; j++)
            ok = lkw__utf8_cont(u[i + j]);
        if (ok && l == 3) {
            uint32_t cp = lkw__utf8_decode(in, n, i);
            ok = cp >= 0x800 && !(cp >= 0xD800 && cp <= 0xDFFF);
        } else if (ok && l == 4) {
            uint32_t cp = lkw__utf8_decode(in, n, i);
            ok = cp >= 0x10000 && cp <= 0x10FFFF;
        }
        if (!ok) {
            i++;
            continue;
        }
        if (l == 1 && (c < 0x20 || c == 0x7F)) {
            if (!multiline) {
                if (c == '\n' || c == '\r' || c == '\t')
                    out[k++] = ' ';
            } else if (c == '\n' || c == '\r') {
                out[k++] = '\n'; /* CR LF and a lone CR: one line break */
                if (c == '\r' && i + 1 < n && in[i + 1] == '\n')
                    i++;
            } else if (c == '\t') {
                memcpy(out + k, "    ", 4);
                k += 4;
            }
        } else {
            memcpy(out + k, in + i, l);
            k += l;
        }
        i += l;
    }
    return k;
}
